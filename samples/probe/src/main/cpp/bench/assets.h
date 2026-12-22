// Loader for the Blender-exported scene pack (OGPK) and ETC1 mip chains (OGTX) in APK assets.
#pragma once

#include <GLES2/gl2.h>
#include <android/asset_manager.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "math.h"

namespace bench {

struct Vertex {
    float px, py, pz;
    int8_t nx, ny, nz, nw;
    float u, v;
    uint8_t ao, tint, seed, a;
};

static_assert(sizeof(Vertex) == 28, "static vertex layout");

struct SkinVertex {
    Vertex base;
    uint8_t bones[4];
    uint8_t weights[4];
};

static_assert(sizeof(SkinVertex) == 36, "skinned vertex layout");

struct Submesh {
    std::string material;
    uint32_t base, first, count;  // 16-bit indices count from the base vertex.
};

struct Mesh {
    std::string name;
    bool skinned = false;
    uint32_t vertex_count = 0, index_count = 0;
    Vec3 lo, hi, center;
    float radius = 0;
    std::vector<Submesh> submeshes;
    const uint8_t* vertices = nullptr;  // Points into Pack::blob.
    const uint16_t* indices = nullptr;
    GLuint vbo = 0, ibo = 0;

    const Vertex* StaticVertices() const { return reinterpret_cast<const Vertex*>(vertices); }

    const SkinVertex* SkinVertices() const { return reinterpret_cast<const SkinVertex*>(vertices); }

    int Stride() const { return skinned ? 36 : 28; }
};

struct Bone {
    std::string name;
    int parent;
    Vec3 head;
};

struct Skeleton {
    std::string name;
    std::vector<Bone> bones;
};

// One instance of a mesh in the static world, laid out by tools/bench_assets/layout.py.
struct Placement {
    uint32_t mesh, sets, kind;
    Vec3 pos;
    Quat rot;
    Vec3 scale;
};

struct Clip {
    std::string name;
    int skeleton = 0, bones = 0;
    int frames = 0;
    float fps = 30;
    std::vector<float> data;  // frames x bones x (quat xyzw, translation xyz)
};

struct Texture {
    int width = 0, height = 0;

    struct Level {
        int width, height;
        std::vector<uint8_t> data;
    };

    std::vector<Level> levels;
    GLuint id = 0;
};

class Pack {
public:
    bool Load(AAssetManager* assets, std::string& error);
    void Upload();  // Creates GL buffers; call again after a context loss.
    const Mesh* FindMesh(const char* name) const;
    const Clip* FindClip(const char* name) const;

    const Skeleton* FindSkeleton(const char* name) const;

    const std::vector<Mesh>& Meshes() const { return meshes_; }

    const std::vector<Placement>& Placements() const { return placements_; }

private:
    std::vector<uint8_t> blob_;
    std::vector<Mesh> meshes_;
    std::vector<Skeleton> skeletons_;
    std::vector<Clip> clips_;
    std::vector<Placement> placements_;
};

bool ReadAsset(AAssetManager* assets, const char* path, std::vector<uint8_t>& out);
bool LoadTexture(AAssetManager* assets, const char* name, Texture& texture, std::string& error);
void UploadTexture(Texture& texture, bool repeat);

}  // namespace bench
