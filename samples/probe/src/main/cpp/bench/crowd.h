// Pedestrians on Recast/Detour: a navigation mesh voxelised from the scene geometry at load and a
// steered crowd per stage. Positions are world metres.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "scene.h"

namespace bench {

class Crowd {
public:
    Crowd();
    ~Crowd();
    // Builds the mesh from the instances' triangles within `half` metres of the centre.
    bool Init(const std::vector<const Instance*>& instances, Vec3 center, float half, int agents, std::string& error);
    void Reset(uint32_t seed);
    void Update(float dt);
    // Sends an agent to the walkable point closest to (x, z); a speed of zero stops it.
    void Walk(int agent, float x, float z, float speed);

    int Count() const { return count_; }

    Vec3 Position(int agent) const;
    Vec3 Velocity(int agent) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    Vec3 center_ = {};
    float half_ = 0;
    int count_ = 0;
};

}  // namespace bench
