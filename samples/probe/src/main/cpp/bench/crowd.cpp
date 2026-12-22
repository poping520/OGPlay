#include "crowd.h"

#include <DetourCommon.h>
#include <DetourCrowd.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshBuilder.h>
#include <DetourNavMeshQuery.h>
#include <Recast.h>

#include <algorithm>

namespace bench {

namespace {

constexpr float kAgentRadius = 0.35f, kAgentHeight = 1.8f, kAgentClimb = 0.4f;

template <typename T, void (*Free)(T*)>
struct Owned {
    T* p;

    explicit Owned(T* pointer) : p(pointer) {}

    ~Owned() { Free(p); }
};

float RandomUnit() {
    return (float)drand48();
}

}  // namespace

struct Crowd::Impl {
    dtNavMesh* mesh = nullptr;
    dtNavMeshQuery* query = nullptr;
    dtCrowd* crowd = nullptr;
    std::vector<int> ids;
    std::vector<Vec3> goals;

    ~Impl() {
        dtFreeCrowd(crowd);
        dtFreeNavMeshQuery(query);
        dtFreeNavMesh(mesh);
    }
};

Crowd::Crowd() : impl_(new Impl) {}

Crowd::~Crowd() {}

bool Crowd::Init(const std::vector<const Instance*>& instances, Vec3 center, float half, int agents,
                 std::string& error) {
    center_ = center;
    half_ = half;
    count_ = agents;
    error = "navigation mesh build failed";
    std::vector<float> vertices;
    std::vector<int> triangles;
    for (const Instance* instance : instances) {
        const Mesh& mesh = *instance->near_mesh;
        int first = (int)vertices.size() / 3;
        for (uint32_t i = 0; i < mesh.vertex_count; ++i) {
            const Vertex& v = mesh.StaticVertices()[i];
            Vec3 p = TransformPoint(instance->model, V3(v.px, v.py, v.pz)) - center;
            vertices.insert(vertices.end(), {p.x, p.y, p.z});
        }
        for (const Submesh& sub : mesh.submeshes)
            for (uint32_t i = 0; i < sub.count; i += 3) {
                int index[3];
                float lo_x = 1e9f, hi_x = -1e9f, lo_z = 1e9f, hi_z = -1e9f;
                for (int k = 0; k < 3; ++k) {
                    index[k] = first + (int)(sub.base + mesh.indices[sub.first + i + (uint32_t)k]);
                    const float* p = &vertices[(size_t)index[k] * 3];
                    lo_x = fminf(lo_x, p[0]), hi_x = fmaxf(hi_x, p[0]), lo_z = fminf(lo_z, p[2]),
                    hi_z = fmaxf(hi_z, p[2]);
                }
                if (hi_x > -half && lo_x < half && hi_z > -half && lo_z < half)
                    triangles.insert(triangles.end(), index, index + 3);
            }
    }

    rcContext context(false);
    rcConfig config = {};
    config.cs = 0.5f, config.ch = 0.2f;
    config.walkableSlopeAngle = 35.0f;
    config.walkableHeight = (int)ceilf(kAgentHeight / config.ch);
    config.walkableClimb = (int)floorf(kAgentClimb / config.ch);
    config.walkableRadius = 1;
    config.maxEdgeLen = 24;
    config.maxSimplificationError = 1.3f;
    // Monotone regions have no holes, which the avenues around the planters would otherwise be full of.
    config.minRegionArea = 64, config.mergeRegionArea = 400;
    config.maxVertsPerPoly = DT_VERTS_PER_POLYGON;
    config.detailSampleDist = 3.0f, config.detailSampleMaxError = 0.2f;
    const float lo[3] = {-half, -4, -half}, hi[3] = {half, 12, half};
    rcVcopy(config.bmin, lo), rcVcopy(config.bmax, hi);
    rcCalcGridSize(config.bmin, config.bmax, config.cs, &config.width, &config.height);

    const int vertex_count = (int)vertices.size() / 3, triangle_count = (int)triangles.size() / 3;
    Owned<rcHeightfield, rcFreeHeightField> field(rcAllocHeightfield());
    if (!rcCreateHeightfield(&context, *field.p, config.width, config.height, config.bmin, config.bmax, config.cs,
                             config.ch))
        return false;
    std::vector<unsigned char> areas((size_t)triangle_count, 0);
    rcMarkWalkableTriangles(&context, config.walkableSlopeAngle, vertices.data(), vertex_count, triangles.data(),
                            triangle_count, areas.data());
    if (!rcRasterizeTriangles(&context, vertices.data(), vertex_count, triangles.data(), areas.data(), triangle_count,
                              *field.p, config.walkableClimb))
        return false;
    rcFilterLowHangingWalkableObstacles(&context, config.walkableClimb, *field.p);
    rcFilterLedgeSpans(&context, config.walkableHeight, config.walkableClimb, *field.p);
    rcFilterWalkableLowHeightSpans(&context, config.walkableHeight, *field.p);
    Owned<rcCompactHeightfield, rcFreeCompactHeightfield> compact(rcAllocCompactHeightfield());
    Owned<rcContourSet, rcFreeContourSet> contours(rcAllocContourSet());
    Owned<rcPolyMesh, rcFreePolyMesh> poly(rcAllocPolyMesh());
    Owned<rcPolyMeshDetail, rcFreePolyMeshDetail> detail(rcAllocPolyMeshDetail());
    if (!rcBuildCompactHeightfield(&context, config.walkableHeight, config.walkableClimb, *field.p, *compact.p) ||
        !rcErodeWalkableArea(&context, config.walkableRadius, *compact.p) ||
        !rcBuildRegionsMonotone(&context, *compact.p, 0, config.minRegionArea, config.mergeRegionArea) ||
        !rcBuildContours(&context, *compact.p, config.maxSimplificationError, config.maxEdgeLen, *contours.p) ||
        !rcBuildPolyMesh(&context, *contours.p, config.maxVertsPerPoly, *poly.p) ||
        !rcBuildPolyMeshDetail(&context, *poly.p, *compact.p, config.detailSampleDist, config.detailSampleMaxError,
                               *detail.p))
        return false;
    for (int i = 0; i < poly.p->npolys; ++i)
        poly.p->flags[i] = poly.p->areas[i] == RC_WALKABLE_AREA ? 1 : 0;

    dtNavMeshCreateParams params = {};
    params.verts = poly.p->verts, params.vertCount = poly.p->nverts;
    params.polys = poly.p->polys, params.polyAreas = poly.p->areas, params.polyFlags = poly.p->flags;
    params.polyCount = poly.p->npolys, params.nvp = poly.p->nvp;
    params.detailMeshes = detail.p->meshes, params.detailVerts = detail.p->verts;
    params.detailVertsCount = detail.p->nverts;
    params.detailTris = detail.p->tris, params.detailTriCount = detail.p->ntris;
    params.walkableHeight = kAgentHeight, params.walkableRadius = kAgentRadius, params.walkableClimb = kAgentClimb;
    rcVcopy(params.bmin, poly.p->bmin), rcVcopy(params.bmax, poly.p->bmax);
    params.cs = config.cs, params.ch = config.ch;
    params.buildBvTree = true;
    unsigned char* data = nullptr;
    int size = 0;
    if (!dtCreateNavMeshData(&params, &data, &size)) return false;
    Impl& s = *impl_;
    s.mesh = dtAllocNavMesh();
    if (dtStatusFailed(s.mesh->init(data, size, DT_TILE_FREE_DATA))) return false;
    s.query = dtAllocNavMeshQuery();
    if (dtStatusFailed(s.query->init(s.mesh, 2048))) return false;
    error.clear();
    return true;
}

void Crowd::Reset(uint32_t seed) {
    Impl& s = *impl_;
    dtFreeCrowd(s.crowd);
    s.crowd = dtAllocCrowd();
    s.crowd->init(count_, 0.6f, s.mesh);
    dtObstacleAvoidanceParams avoid = *s.crowd->getObstacleAvoidanceParams(0);
    avoid.velBias = 0.5f;
    avoid.adaptiveDivs = 5, avoid.adaptiveRings = 2, avoid.adaptiveDepth = 2;
    s.crowd->setObstacleAvoidanceParams(0, &avoid);
    s.ids.assign((size_t)count_, -1);
    s.goals.assign((size_t)count_, V3(1e9f, 0, 0));
    srand48((long)seed);
    dtQueryFilter filter;
    for (int i = 0; i < count_; ++i) {
        dtPolyRef ref = 0;
        float at[3] = {0, 0, 0};
        s.query->findRandomPoint(&filter, RandomUnit, &ref, at);
        dtCrowdAgentParams params = {};
        params.radius = kAgentRadius, params.height = kAgentHeight;
        params.maxAcceleration = 5.0f, params.maxSpeed = 1.4f;
        params.collisionQueryRange = 4.0f, params.pathOptimizationRange = 12.0f;
        params.separationWeight = 1.5f;
        params.updateFlags =
            DT_CROWD_ANTICIPATE_TURNS | DT_CROWD_OBSTACLE_AVOIDANCE | DT_CROWD_SEPARATION | DT_CROWD_OPTIMIZE_VIS;
        s.ids[(size_t)i] = s.crowd->addAgent(at, &params);
    }
}

void Crowd::Update(float dt) {
    impl_->crowd->update(dt, nullptr);
}

void Crowd::Walk(int agent, float x, float z, float speed) {
    Impl& s = *impl_;
    int id = s.ids[(size_t)agent];
    if (id < 0) return;
    if (speed <= 0) {
        if (s.goals[(size_t)agent].y != 0) return;
        s.goals[(size_t)agent] = V3(1e9f, 1, 0);
        s.crowd->resetMoveTarget(id);
        return;
    }
    dtCrowdAgentParams params = s.crowd->getAgent(id)->params;
    if (params.maxSpeed != speed) {
        params.maxSpeed = speed;
        s.crowd->updateAgentParameters(id, &params);
    }
    Vec3 goal = V3(x - center_.x, 0, z - center_.z);
    if (Length(goal - s.goals[(size_t)agent]) < 0.5f) return;
    s.goals[(size_t)agent] = goal;
    const float at[3] = {goal.x, 0, goal.z}, reach[3] = {12, 4, 12};
    dtQueryFilter filter;
    dtPolyRef ref = 0;
    float nearest[3];
    s.query->findNearestPoly(at, reach, &filter, &ref, nearest);
    if (ref) s.crowd->requestMoveTarget(id, ref, nearest);
}

Vec3 Crowd::Position(int agent) const {
    const float* p = impl_->crowd->getAgent(impl_->ids[(size_t)agent])->npos;
    return center_ + V3(p[0], p[1], p[2]);
}

Vec3 Crowd::Velocity(int agent) const {
    const float* v = impl_->crowd->getAgent(impl_->ids[(size_t)agent])->vel;
    return V3(v[0], v[1], v[2]);
}

}  // namespace bench
