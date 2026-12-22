// Rigid and soft bodies on Bullet: the skyway and its fragments, cargo crates, the delivery drones
// and the plaza banners, plus ray casts against the skyline for pilots. The world is rebuilt at the
// start of every loop so each pass replays the same contacts.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "config.h"
#include "scene.h"

namespace bench {

struct Body {
    Mat4 model;
    Vec3 pos, vel;
    int mesh = 0;
    bool active = false;
};

class Physics {
public:
    Physics();
    ~Physics();
    bool Init(const Pack& pack, const World& world, std::string& error);
    void Reset();
    void Step(float dt);

    // Radial impulse on everything loose within `radius`.
    void Blast(Vec3 pos, float radius, float speed);
    // Cuts the skyway at the given section and throws its fragments.
    void Collapse(Vec3 hit);
    void DropCrate(int index, Vec3 pos);
    void Wind(Vec3 velocity);

    void PushDrone(int index, Vec3 acceleration);
    // Distance to the skyline along a ray, up to `reach`; normal is that of the surface hit.
    float CastRay(Vec3 from, Vec3 direction, float reach, Vec3* normal) const;

    int ActiveBodies() const;

    std::vector<Body> sections, fragments, crates, drones;
    // Banner nodes row by row, kBannerW x kBannerH each.
    std::vector<Vec3> banner_nodes, banner_normals;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace bench
