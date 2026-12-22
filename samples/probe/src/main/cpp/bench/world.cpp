// The static city: instances and their levels of detail, per-cell batching of the filler towers and
// the traffic lanes.
#include <stdio.h>

#include <algorithm>
#include <map>

#include "scene.h"

namespace bench {

namespace {

constexpr float kCellSize = 1200.0f;
constexpr uint32_t kKindFiller = 1;

const char* const kMaterialNames[kMatCount] = {"palette", "white", "glass", "deck", "hull", "green"};

Vec3 Kit(float x, float y, float z) {  // Layout units of layout.py: 10 m, Z up.
    return V3(x * 10, z * 10, -y * 10);
}

void Grow(Vec3& lo, Vec3& hi, Vec3 p) {
    lo = V3(fminf(lo.x, p.x), fminf(lo.y, p.y), fminf(lo.z, p.z));
    hi = V3(fmaxf(hi.x, p.x), fmaxf(hi.y, p.y), fmaxf(hi.z, p.z));
}

void Finish(Lane& lane) {
    lane.lengths.push_back(0);
    for (size_t i = 0; i < lane.points.size(); ++i) {
        lane.total += Length(lane.points[(i + 1) % lane.points.size()] - lane.points[i]);
        lane.lengths.push_back(lane.total);
    }
}

// Elliptical orbits around a centre, as the skyline's ring roads.
Lane Orbit(uint32_t sets, float cx, float cy, float radius, float squash, float height, float wave) {
    Lane lane;
    lane.sets = sets;
    for (int i = 0; i < 64; ++i) {
        float a = kTau * i / 64;
        lane.points.push_back(Kit(cx + cosf(a) * radius, cy + sinf(a) * radius * squash, height + wave * sinf(a * 5)));
    }
    Finish(lane);
    return lane;
}

Lane Loop(uint32_t sets, std::initializer_list<Vec3> corners) {
    std::vector<Vec3> keys(corners);
    Lane lane;
    lane.sets = sets;
    size_t n = keys.size();
    for (size_t i = 0; i < n; ++i) {
        const Vec3 p0 = keys[(i + n - 1) % n], p1 = keys[i], p2 = keys[(i + 1) % n], p3 = keys[(i + 2) % n];
        for (int k = 0; k < 10; ++k) {
            float u = k / 10.0f, u2 = u * u, u3 = u2 * u;
            Vec3 p =
                (p1 * 2 + (p2 - p0) * u + (p0 * 2 - p1 * 5 + p2 * 4 - p3) * u2 + (p1 * 3 - p0 - p2 * 3 + p3) * u3) *
                0.5f;
            lane.points.push_back(Kit(p.x, p.y, p.z));
        }
    }
    Finish(lane);
    return lane;
}

}  // namespace

int MaterialFromName(const std::string& name) {
    for (int i = 0; i < kMatCount; ++i)
        if (name == kMaterialNames[i]) return i;
    return kMatPalette;
}

Vec3 Lane::Eval(float s, Vec3* tangent) const {
    s = fmodf(s, total);
    if (s < 0) s += total;
    size_t i = (size_t)(std::upper_bound(lengths.begin(), lengths.end(), s) - lengths.begin());
    i = i < 1 ? 0 : (i > points.size() ? points.size() - 1 : i - 1);
    const Vec3 a = points[i], b = points[(i + 1) % points.size()];
    float span = lengths[i + 1] - lengths[i];
    if (tangent) *tangent = Normalize(b - a);
    return Lerp(a, b, span > 0 ? (s - lengths[i]) / span : 0);
}

bool World::Build(const Pack& pack, std::string& error) {
    std::map<std::pair<uint32_t, int>, int> cell_index;
    for (size_t index = 0; index < pack.Placements().size(); ++index) {
        const Placement& p = pack.Placements()[index];
        Instance instance;
        instance.near_mesh = &pack.Meshes()[p.mesh];
        std::string far_name = instance.near_mesh->name;
        far_name.back() = '1';
        const Mesh* far_mesh = pack.FindMesh(far_name.c_str());
        instance.far_mesh = far_mesh ? far_mesh : instance.near_mesh;
        instance.sets = p.sets;
        instance.model = Compose(p.pos, p.rot, p.scale);
        instance.seed = (float)(Hash((uint32_t)index + 1) & 255) / 255.0f;
        instance.lo = V3(1e30f, 1e30f, 1e30f), instance.hi = V3(-1e30f, -1e30f, -1e30f);
        const Vec3 &a = instance.near_mesh->lo, &b = instance.near_mesh->hi;
        for (int k = 0; k < 8; ++k)
            Grow(instance.lo, instance.hi,
                 TransformPoint(instance.model, V3(k & 1 ? b.x : a.x, k & 2 ? b.y : a.y, k & 4 ? b.z : a.z)));
        instance.center = (instance.lo + instance.hi) * 0.5f;
        instance.radius = Length(instance.hi - instance.lo) * 0.5f;
        if (p.kind != kKindFiller) {
            landmarks.push_back(instance);
            continue;
        }
        int cx = (int)floorf(p.pos.x / kCellSize) + 64, cz = (int)floorf(p.pos.z / kCellSize) + 64;
        auto found = cell_index.find({p.sets, cx * 128 + cz});
        if (found == cell_index.end()) {
            found = cell_index.insert({{p.sets, cx * 128 + cz}, (int)cells.size()}).first;
            cells.push_back({p.sets, instance.lo, instance.hi, {}, {}});
        }
        Cell& cell = cells[(size_t)found->second];
        Grow(cell.lo, cell.hi, instance.lo);
        Grow(cell.lo, cell.hi, instance.hi);
        cell.instances.push_back((int)fillers.size());
        fillers.push_back(instance);
    }
    for (Cell& cell : cells) {
        int open[kMatCount];
        std::fill(open, open + kMatCount, -1);
        for (int index : cell.instances) {
            const Instance& instance = fillers[(size_t)index];
            const Mesh& mesh = *instance.far_mesh;
            for (const Submesh& sub : mesh.submeshes) {
                int material = MaterialFromName(sub.material);
                uint32_t end = 0;
                for (uint32_t i = 0; i < sub.count; ++i)
                    end = std::max(end, (uint32_t)mesh.indices[sub.first + i] + 1);
                if (open[material] < 0 || batches[(size_t)open[material]].vertices.size() + end > 65535) {
                    open[material] = (int)batches.size();
                    cell.batches.push_back(open[material]);
                    batches.push_back(Batch());
                    batches.back().material = material;
                    batches.back().lo = cell.lo, batches.back().hi = cell.hi;
                }
                Batch& batch = batches[(size_t)open[material]];
                uint16_t base = (uint16_t)batch.vertices.size();
                const Vertex* source = mesh.StaticVertices() + sub.base;
                for (uint32_t i = 0; i < end; ++i) {
                    Vertex v = source[i];
                    Vec3 q = TransformPoint(instance.model, V3(v.px, v.py, v.pz));
                    Vec3 n = Normalize(TransformDir(instance.model, V3(v.nx, v.ny, v.nz)));
                    v.px = q.x, v.py = q.y, v.pz = q.z;
                    v.nx = (int8_t)lrintf(n.x * 127), v.ny = (int8_t)lrintf(n.y * 127);
                    v.nz = (int8_t)lrintf(n.z * 127);
                    v.seed = (uint8_t)(instance.seed * 255);
                    batch.vertices.push_back(v);
                }
                for (uint32_t i = 0; i < sub.count; ++i)
                    batch.indices.push_back((uint16_t)(base + mesh.indices[sub.first + i]));
            }
        }
    }
    if (landmarks.empty() || cells.empty()) {
        error = "scene pack has no placements";
        return false;
    }

    // Lane 0 is the hero run of shot 2; its radius is the corridor layout.py keeps free.
    lanes.push_back(Orbit(kSetCity, 18, 70, 108, 0.9f, 60, 3));
    lanes.push_back(Orbit(kSetCity, 18, 70, 110, 0.9f, 44, 4));
    lanes.push_back(Orbit(kSetCity, 18, 70, 106, 0.9f, 86, 5));
    lanes.push_back(
        Loop(kSetCity,
             {{-240, -190, 52}, {-90, -165, 60}, {40, -178, 54}, {190, -120, 66}, {230, -260, 70}, {0, -320, 62}}));
    lanes.push_back(Loop(kSetDescent, {{-300, 220, 40}, {-90, 190, 52}, {80, 200, 48}, {300, 260, 60}, {60, 340, 70}}));
    lanes.push_back(
        Loop(kSetDescent, {{260, 150, 75}, {60, 180, 66}, {-140, 260, 58}, {-300, 420, 50}, {60, 420, 64}}));
    lanes.push_back(Loop(kSetBridge, {{-300, 150, 40}, {-60, 170, 52}, {120, 140, 48}, {300, 200, 60}, {0, 300, 50}}));
    return true;
}

}  // namespace bench
