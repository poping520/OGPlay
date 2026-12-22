#include "physics.h"

#include <BulletCollision/CollisionShapes/btShapeHull.h>
#include <BulletSoftBody/btSoftBodyHelpers.h>
#include <BulletSoftBody/btSoftBodyRigidBodyCollisionConfiguration.h>
#include <BulletSoftBody/btSoftRigidDynamicsWorld.h>
#include <btBulletDynamicsCommon.h>
#include <stdio.h>

#include <algorithm>

namespace bench {

namespace {

enum Group : int { kLoose = 1, kDroneGroup = 2, kCityGroup = 4, kBridgeCity = 8, kDeckGroup = 16, kBridge = 32 };

constexpr float kSectionLength = kBridgeLength / kBridgeSections;
constexpr int kDebrisMeshes = 12;
constexpr int kDebrisSizes = 3;
const float kDebrisScale[kDebrisSizes] = {0.45f, 0.75f, 1.1f};

btVector3 B(Vec3 v) {
    return btVector3(v.x, v.y, v.z);
}

Vec3 V(const btVector3& v) {
    return V3(v.x(), v.y(), v.z());
}

Mat4 ToMat(const btTransform& t) {
    Mat4 m;
    t.getOpenGLMatrix(m.m);
    return m;
}

float BridgeHeight(float x) {  // bridge_height() of towers.py in metres.
    return 70.0f * sinf(kPi * x / kBridgeLength) * kBridgeLength / 1200.0f;
}

}  // namespace

struct Physics::Impl {
    // Shapes live for the whole run; everything in Dynamic is rebuilt each loop.
    std::vector<std::unique_ptr<btCollisionShape>> shapes;
    btCollisionShape* section_shape = nullptr;
    btCollisionShape* crate_shape = nullptr;
    btCollisionShape* drone_shape = nullptr;
    btCollisionShape* debris_shapes[kDebrisMeshes * kDebrisSizes] = {};

    struct Fixed {
        btCollisionShape* shape;
        btTransform transform;
        int group;
    };

    std::vector<Fixed> fixed;

    struct Dynamic {
        btSoftBodyRigidBodyCollisionConfiguration configuration;
        btCollisionDispatcher dispatcher{&configuration};
        btDbvtBroadphase broadphase;
        btSequentialImpulseConstraintSolver solver;
        btSoftRigidDynamicsWorld world{&dispatcher, &broadphase, &solver, &configuration};
        std::vector<std::unique_ptr<btCollisionObject>> objects;
        std::vector<std::unique_ptr<btTypedConstraint>> constraints;
        btRigidBody* sections[kBridgeSections] = {};
        btRigidBody* fragments[kFragments] = {};
        btRigidBody* crates[kCrates] = {};
        btRigidBody* drones[kDrones] = {};
        btSoftBody* banners[kBanners] = {};
        bool hanger[kBridgeSections];
        btTransform rest[kBridgeSections];

        ~Dynamic() {
            for (auto& constraint : constraints)
                world.removeConstraint(constraint.get());
            for (btSoftBody* banner : banners)
                if (banner) world.removeSoftBody(banner), delete banner;
            for (auto& object : objects)
                world.removeCollisionObject(object.get());
        }
    };

    std::unique_ptr<Dynamic> d;
    Vec3 wind = {6, 0, 2};
    int tick = 0;

    template <typename T>
    T* Keep(T* shape) {
        shapes.emplace_back(shape);
        return shape;
    }

    btRigidBody* Add(btCollisionShape* shape, const btTransform& at, float mass, int group, int mask) {
        btVector3 inertia(0, 0, 0);
        if (mass > 0) shape->calculateLocalInertia(mass, inertia);
        btRigidBody::btRigidBodyConstructionInfo info(mass, nullptr, shape, inertia);
        info.m_startWorldTransform = at;
        info.m_friction = 0.7f;
        info.m_restitution = 0.15f;
        btRigidBody* body = new btRigidBody(info);
        d->objects.emplace_back(body);
        d->world.addRigidBody(body, group, mask);
        return body;
    }
};

Physics::Physics() : impl_(new Impl) {}

Physics::~Physics() {}

bool Physics::Init(const Pack& pack, const World& world, std::string& error) {
    Impl& s = *impl_;
    s.section_shape = s.Keep(new btBoxShape(btVector3(kSectionLength * 0.49f, 9.0f, 58.0f)));
    s.crate_shape = s.Keep(new btBoxShape(btVector3(4.2f, 3.4f, 4.2f)));
    s.drone_shape = s.Keep(new btSphereShape(6.0f));
    for (int i = 0; i < kDebrisMeshes; ++i) {
        char name[32];
        snprintf(name, sizeof(name), i < 6 ? "slab%d" : "shard%d", i % 6);
        const Mesh* mesh = pack.FindMesh(name);
        if (!mesh) {
            error = std::string("scene pack lacks ") + name;
            return false;
        }
        btConvexHullShape full;
        for (uint32_t v = 0; v < mesh->vertex_count; ++v) {
            const Vertex& p = mesh->StaticVertices()[v];
            full.addPoint(btVector3(p.px, p.py, p.pz), false);
        }
        full.recalcLocalAabb();
        btShapeHull hull(&full);
        hull.buildHull(full.getMargin());
        for (int k = 0; k < kDebrisSizes; ++k) {
            btConvexHullShape* shape = s.Keep(new btConvexHullShape(
                reinterpret_cast<const btScalar*>(hull.getVertexPointer()), hull.numVertices(), sizeof(btVector3)));
            shape->setLocalScaling(btVector3(kDebrisScale[k], kDebrisScale[k], kDebrisScale[k]));
            s.debris_shapes[i * kDebrisSizes + k] = shape;
        }
    }
    // The skyline as upright boxes, slimmer than the mesh bounds that include rings and masts.
    auto tower = [&](const Instance& instance) {
        if (!(instance.sets & (kSetCity | kSetBridge)) || instance.radius < 150 || instance.near_mesh->name[0] == 's')
            return;
        Vec3 half = (instance.hi - instance.lo) * 0.5f;
        half.x *= 0.62f, half.z *= 0.62f;
        btTransform at(btQuaternion::getIdentity(), B(instance.center));
        s.fixed.push_back({s.Keep(new btBoxShape(B(half))), at, instance.sets & kSetCity ? kCityGroup : kBridgeCity});
    };
    for (const Instance& instance : world.landmarks)
        if (instance.near_mesh->name.compare(0, 5, "plaza") != 0 &&
            instance.near_mesh->name.compare(0, 8, "platform") != 0)
            tower(instance);
    for (const Instance& instance : world.fillers)
        tower(instance);
    s.fixed.push_back({s.Keep(new btCylinderShape(btVector3(520, 20, 520))),
                       btTransform(btQuaternion::getIdentity(), B(kPlazaCenter - V3(0, 20, 0))), kDeckGroup});

    sections.resize(kBridgeSections);
    fragments.resize(kFragments);
    crates.resize(kCrates);
    drones.resize(kDrones);
    banner_nodes.resize(kBanners * kBannerW * kBannerH);
    banner_normals.resize(banner_nodes.size());
    Reset();
    return true;
}

void Physics::Reset() {
    Impl& s = *impl_;
    s.d.reset();
    s.d.reset(new Impl::Dynamic);
    Impl::Dynamic& d = *s.d;
    s.tick = 0;
    d.world.setGravity(btVector3(0, -9.81f, 0));
    d.world.getDispatchInfo().m_enableSPU = false;
    d.world.getSolverInfo().m_numIterations = 8;
    d.world.setForceUpdateAllAabbs(false);
    d.world.getWorldInfo().m_gravity = btVector3(0, -9.81f, 0);
    d.world.getWorldInfo().air_density = 0.12f;
    d.solver.setRandSeed(7);
    for (const Impl::Fixed& f : s.fixed)
        s.Add(f.shape, f.transform, 0, f.group, kLoose | kDroneGroup);

    // The skyway: heavy sections on hangers, hinged to each other across the deck.
    btTransform root(btQuaternion(btVector3(0, 1, 0), kBridgeHeading), B(kBridgeStart));
    for (int i = 0; i < kBridgeSections; ++i) {
        float x = (i + 0.5f) * kSectionLength;
        d.rest[i] = root * btTransform(btQuaternion::getIdentity(), btVector3(x, BridgeHeight(x) - 9.0f, 0));
        bool anchored = i == 0 || i == kBridgeSections - 1;
        d.sections[i] = s.Add(s.section_shape, d.rest[i], anchored ? 0.0f : 900.0f, kBridge, kLoose);
        d.sections[i]->setDamping(0.05f, 0.2f);
        d.sections[i]->setActivationState(DISABLE_DEACTIVATION);
        d.hanger[i] = true;
        sections[(size_t)i].mesh = i;
        if (i == 0) continue;
        btVector3 joint = root * btVector3(i * kSectionLength, BridgeHeight(i * kSectionLength) - 9.0f, 0);
        btVector3 axis = root.getBasis() * btVector3(0, 0, 1);
        btRigidBody &a = *d.sections[i - 1], &b = *d.sections[i];
        btHingeConstraint* hinge = new btHingeConstraint(
            a, b, a.getWorldTransform().inverse() * joint, b.getWorldTransform().inverse() * joint,
            a.getWorldTransform().getBasis().transpose() * axis, b.getWorldTransform().getBasis().transpose() * axis);
        hinge->setLimit(-0.9f, 0.9f);
        d.constraints.emplace_back(hinge);
        d.world.addConstraint(hinge, true);
    }
    for (int i = 0; i < kFragments; ++i)
        fragments[(size_t)i].active = false;

    // Crates settle into stacks beside the launch pads.
    for (int i = 0; i < kCrates; ++i) {
        int stack = i / 8, level = (i % 8) / 4, slot = i % 4;
        Vec3 pos = kPlazaCenter + V3(-96.0f + stack * 46.0f + (slot & 1) * 9.0f, 3.6f + level * 7.0f,
                                     418.0f + (slot >> 1) * 9.0f + stack % 2 * 14.0f);
        d.crates[i] = s.Add(s.crate_shape, btTransform(btQuaternion(btVector3(0, 1, 0), 0.05f * (i % 5)), B(pos)), 4.0f,
                            kLoose, kLoose | kDeckGroup);
        crates[(size_t)i].active = true;
    }
    for (int i = 0; i < kDrones; ++i) {
        float a = kTau * i / kDrones;
        Vec3 pos =
            kPlazaCenter + V3(cosf(a) * (180 + 6 * (i % 9)), 60.0f + 14 * (i % 7), sinf(a) * (180 + 6 * (i % 9)));
        d.drones[i] = s.Add(s.drone_shape, btTransform(btQuaternion::getIdentity(), B(pos)), 1.0f, kDroneGroup,
                            kDroneGroup | kDeckGroup | kCityGroup);
        d.drones[i]->setGravity(btVector3(0, 0, 0));
        d.drones[i]->setDamping(0.1f, 0.6f);
        d.drones[i]->setActivationState(DISABLE_DEACTIVATION);
        drones[(size_t)i].active = true;
    }

    // Banners hang from a rail beside the avenue the plaza shot looks along.
    for (int k = 0; k < kBanners; ++k) {
        Vec3 out = V3(-0.5f, 0, 0.866f), across = V3(0.866f, 0, 0.5f);
        Vec3 anchor =
            kPlazaCenter + out * (205.0f + 42.0f * (k / 2)) + across * (k % 2 ? 31.0f : -31.0f) + V3(0, 25, 0);
        btVector3 left = B(anchor - across * 3.5f), right = B(anchor + across * 3.5f);
        btVector3 drop(0, -20, 0);
        btSoftBody* cloth = btSoftBodyHelpers::CreatePatch(d.world.getWorldInfo(), left, right, left + drop,
                                                           right + drop, kBannerW, kBannerH, 0, true);
        cloth->m_cfg.piterations = 3;
        cloth->m_cfg.kDP = 0.01f;
        cloth->m_cfg.kLF = 0.05f;
        cloth->m_cfg.kDG = 0.02f;
        cloth->m_cfg.aeromodel = btSoftBody::eAeroModel::V_TwoSided;
        cloth->m_materials[0]->m_kLST = 0.9f;
        cloth->setTotalMass(90.0f);
        for (int x = 0; x < kBannerW; ++x)  // The whole top hem is on the rail.
            cloth->setMass(x, 0);
        d.world.addSoftBody(cloth, kLoose, 0);
        d.banners[k] = cloth;
    }
    Step(kStep);
}

void Physics::Step(float dt) {
    Impl::Dynamic& d = *impl_->d;
    ++impl_->tick;
    // Hangers pull each section back to its rest height and level it.
    for (int i = 1; i + 1 < kBridgeSections; ++i) {
        if (!d.hanger[i]) continue;
        btRigidBody& b = *d.sections[i];
        const float mass = 1.0f / b.getInvMass();
        btVector3 offset = d.rest[i].getOrigin() - b.getWorldTransform().getOrigin();
        b.applyCentralForce((offset * 14.0f - b.getLinearVelocity() * 3.0f + btVector3(0, 9.81f, 0)) * mass);
        btVector3 up = b.getWorldTransform().getBasis().getColumn(0).cross(d.rest[i].getBasis().getColumn(0));
        b.setAngularVelocity(b.getAngularVelocity() * 0.96f + up * 0.12f);
    }
    float gust = 1.0f + 0.5f * sinf(impl_->tick * 0.021f) + 0.3f * sinf(impl_->tick * 0.057f);
    for (btSoftBody* banner : d.banners)
        banner->setWindVelocity(B(impl_->wind * gust));
    d.world.stepSimulation(dt, 0);

    auto read = [](Body& out, const btRigidBody* body, Vec3 offset, float scale) {
        const btTransform& t = body->getWorldTransform();
        out.pos = V(t.getOrigin());
        out.vel = V(body->getLinearVelocity());
        out.model = Mul(ToMat(t), Translation(offset));
        if (scale != 1.0f)
            for (int k = 0; k < 11; ++k)
                out.model.m[k] *= scale;
    };
    for (int i = 0; i < kBridgeSections; ++i) {
        float x = (i + 0.5f) * kSectionLength;
        read(sections[(size_t)i], d.sections[i], V3(-x, 9.0f - BridgeHeight(x), 0), 1);
    }
    for (int i = 0; i < kFragments; ++i)
        if (d.fragments[i]) read(fragments[(size_t)i], d.fragments[i], V3(0, 0, 0), kDebrisScale[i % kDebrisSizes]);
    for (int i = 0; i < kCrates; ++i)
        read(crates[(size_t)i], d.crates[i], V3(0, 0, 0), 1);
    for (int i = 0; i < kDrones; ++i)
        read(drones[(size_t)i], d.drones[i], V3(0, 0, 0), 1);
    size_t at = 0;
    for (const btSoftBody* banner : d.banners)
        for (int n = 0; n < banner->m_nodes.size(); ++n, ++at) {
            banner_nodes[at] = V(banner->m_nodes[n].m_x);
            banner_normals[at] = V(banner->m_nodes[n].m_n);
        }
}

void Physics::Blast(Vec3 pos, float radius, float speed) {
    Impl::Dynamic& d = *impl_->d;
    auto push = [&](btRigidBody* body) {
        if (!body || body->getInvMass() == 0) return;
        btVector3 away = body->getWorldTransform().getOrigin() - B(pos);
        float distance = away.length();
        if (distance > radius || distance < 1e-3f) return;
        float k = speed * (1.0f - distance / radius);
        body->activate(true);
        body->setLinearVelocity(body->getLinearVelocity() + away * (k / distance) + btVector3(0, k * 0.3f, 0));
        body->setAngularVelocity(body->getAngularVelocity() +
                                 btVector3(away.z(), away.x(), away.y()) * (0.12f * k / distance));
    };
    for (btRigidBody* body : d.crates)
        push(body);
    for (btRigidBody* body : d.drones)
        push(body);
    for (btRigidBody* body : d.fragments)
        push(body);
}

void Physics::Collapse(Vec3 hit) {
    Impl& s = *impl_;
    Impl::Dynamic& d = *s.d;
    btTransform root(btQuaternion(btVector3(0, 1, 0), kBridgeHeading), B(kBridgeStart));
    int center = (int)((root.inverse() * B(hit)).x() / kSectionLength);
    center = std::max(4, std::min(kBridgeSections - 5, center));
    // Hinges i join sections i and i + 1. The hit frees the middle; its neighbours stay hinged and swing.
    for (int i = center - 2; i <= center + 1; ++i)
        d.constraints[(size_t)i]->setEnabled(false);
    Rng rng(0xB21D6Eu);
    for (int i = center - 3; i <= center + 3; ++i) {
        d.hanger[i] = false;
        if (abs(i - center) > 1) continue;
        d.sections[i]->setLinearVelocity(btVector3(rng.Range(-4, 4), -12, rng.Range(-10, 4)));
        d.sections[i]->setAngularVelocity(
            btVector3(rng.Range(-0.4f, 0.4f), rng.Range(-0.2f, 0.2f), (i - center) * 0.35f));
    }
    for (int i = 0; i < kFragments; ++i) {
        // Slabs first, then mostly shards.
        int mesh = i < 42 ? i % 6 : 6 + rng.Int(6);
        Vec3 dir = rng.Direction();
        float reach = powf(rng.Unit(), 0.7f);
        Vec3 pos = hit + V3(dir.x * 150 * reach, dir.y * 40 * reach - 10, dir.z * 70 * reach);
        btQuaternion turn(btVector3(dir.y, dir.z, dir.x), rng.Range(0, kTau));
        int size = i % kDebrisSizes;
        btRigidBody* body = s.Add(s.debris_shapes[mesh * kDebrisSizes + size], btTransform(turn, B(pos)),
                                  mesh < 6 ? 60.0f * kDebrisScale[size] : 6.0f, kLoose, kLoose | kBridgeCity | kBridge);
        float speed = rng.Range(25, 130) * (mesh < 6 ? 0.8f : 1.35f);
        body->setLinearVelocity(
            btVector3(dir.x * speed, fabsf(dir.y) * speed * 0.9f - 6, dir.z * speed + speed * 0.35f));
        body->setAngularVelocity(btVector3(rng.Range(-2, 2), rng.Range(-2, 2), rng.Range(-2, 2)));
        body->setDamping(0.04f, 0.05f);
        d.fragments[i] = body;
        fragments[(size_t)i].mesh = mesh;
        fragments[(size_t)i].active = true;
    }
}

void Physics::DropCrate(int index, Vec3 pos) {
    btRigidBody* body = impl_->d->crates[index];
    body->setWorldTransform(btTransform(btQuaternion(btVector3(0, 1, 0), 0.4f), B(pos)));
    body->setInterpolationWorldTransform(body->getWorldTransform());
    body->setLinearVelocity(btVector3(0, -4, 0));
    body->setAngularVelocity(btVector3(0.3f, 0.2f, -0.4f));
    body->activate(true);
}

void Physics::Wind(Vec3 velocity) {
    impl_->wind = velocity;
}

void Physics::PushDrone(int index, Vec3 acceleration) {
    btRigidBody* body = impl_->d->drones[index];
    body->applyCentralForce(B(acceleration));
}

float Physics::CastRay(Vec3 from, Vec3 direction, float reach, Vec3* normal) const {
    btVector3 a = B(from), b = B(from + direction * reach);
    btCollisionWorld::ClosestRayResultCallback hit(a, b);
    hit.m_collisionFilterGroup = kLoose;
    hit.m_collisionFilterMask = kCityGroup;
    impl_->d->world.rayTest(a, b, hit);
    if (!hit.hasHit()) return reach;
    *normal = V(hit.m_hitNormalWorld);
    return hit.m_closestHitFraction * reach;
}

int Physics::ActiveBodies() const {
    int count = 0;
    const btCollisionObjectArray& objects = impl_->d->world.getCollisionObjectArray();
    for (int i = 0; i < objects.size(); ++i)
        if (!objects[i]->isStaticObject() && objects[i]->isActive()) ++count;
    return count;
}

}  // namespace bench
