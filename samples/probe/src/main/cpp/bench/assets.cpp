#include "assets.h"

#include <GLES2/gl2ext.h>
#include <string.h>

namespace bench {

bool ReadAsset(AAssetManager* assets, const char* path, std::vector<uint8_t>& out) {
    AAsset* asset = AAssetManager_open(assets, path, AASSET_MODE_STREAMING);
    if (!asset) return false;
    out.resize((size_t)AAsset_getLength(asset));
    size_t done = 0;
    while (done < out.size()) {
        int n = AAsset_read(asset, out.data() + done, out.size() - done);
        if (n <= 0) break;
        done += (size_t)n;
    }
    AAsset_close(asset);
    return done == out.size();
}

namespace {

struct Reader {
    const uint8_t* data;
    size_t size, at = 0;
    bool ok = true;

    const uint8_t* Take(size_t n) {
        if (at + n > size) {
            ok = false;
            return nullptr;
        }
        const uint8_t* p = data + at;
        at += n;
        return p;
    }

    uint32_t U32() {
        const uint8_t* p = Take(4);
        uint32_t v = 0;
        if (p) memcpy(&v, p, 4);
        return v;
    }

    float F32() {
        uint32_t v = U32();
        float f;
        memcpy(&f, &v, 4);
        return f;
    }

    std::string Name(size_t n) {
        const uint8_t* p = Take(n);
        return p ? std::string(reinterpret_cast<const char*>(p), strnlen(reinterpret_cast<const char*>(p), n)) : "";
    }

    void Align() { at = (at + 3) & ~size_t(3); }
};

}  // namespace

bool Pack::Load(AAssetManager* assets, std::string& error) {
    if (!ReadAsset(assets, "bench/scene.ogpak", blob_)) {
        error = "missing asset bench/scene.ogpak";
        return false;
    }
    Reader r{blob_.data(), blob_.size()};
    const uint8_t* magic = r.Take(4);
    if (!magic || memcmp(magic, "OGPK", 4) != 0 || r.U32() != 2) {
        error = "bad scene pack header";
        return false;
    }
    uint32_t mesh_count = r.U32(), skeleton_count = r.U32(), clip_count = r.U32();
    uint32_t placement_count = r.U32();
    r.Take(8);
    meshes_.resize(mesh_count);
    for (Mesh& mesh : meshes_) {
        mesh.name = r.Name(32);
        mesh.skinned = r.U32() & 1;
        mesh.vertex_count = r.U32();
        mesh.index_count = r.U32();
        uint32_t submeshes = r.U32();
        mesh.lo = V3(r.F32(), r.F32(), r.F32());
        mesh.hi = V3(r.F32(), r.F32(), r.F32());
        mesh.center = (mesh.lo + mesh.hi) * 0.5f;
        mesh.radius = Length(mesh.hi - mesh.lo) * 0.5f;
        for (uint32_t i = 0; i < submeshes; ++i) {
            Submesh sub;
            sub.material = r.Name(24);
            sub.base = r.U32();
            sub.first = r.U32();
            sub.count = r.U32();
            mesh.submeshes.push_back(sub);
        }
        mesh.vertices = r.Take((size_t)mesh.vertex_count * mesh.Stride());
        r.Align();
        mesh.indices = reinterpret_cast<const uint16_t*>(r.Take((size_t)mesh.index_count * 2));
        r.Align();
    }
    skeletons_.resize(skeleton_count);
    for (Skeleton& skeleton : skeletons_) {
        skeleton.name = r.Name(32);
        uint32_t count = r.U32();
        for (uint32_t i = 0; i < count && r.ok; ++i) {
            Bone bone;
            bone.name = r.Name(24);
            bone.parent = (int)r.U32();
            bone.head = V3(r.F32(), r.F32(), r.F32());
            skeleton.bones.push_back(bone);
        }
    }
    clips_.resize(clip_count);
    for (Clip& clip : clips_) {
        clip.name = r.Name(32);
        clip.skeleton = (int)r.U32();
        clip.frames = (int)r.U32();
        clip.fps = r.F32();
        r.U32();
        if (clip.skeleton < 0 || clip.skeleton >= (int)skeletons_.size()) {
            error = "bad clip skeleton";
            return false;
        }
        clip.bones = (int)skeletons_[(size_t)clip.skeleton].bones.size();
        size_t floats = (size_t)clip.frames * clip.bones * 7;
        const uint8_t* p = r.Take(floats * 4);
        if (p) clip.data.assign(reinterpret_cast<const float*>(p), reinterpret_cast<const float*>(p) + floats);
    }
    const uint8_t* placements = r.Take((size_t)placement_count * sizeof(Placement));
    if (placements) {
        placements_.resize(placement_count);
        memcpy(placements_.data(), placements, (size_t)placement_count * sizeof(Placement));
        for (const Placement& p : placements_)
            if (p.mesh >= mesh_count) r.ok = false;
    }
    if (!r.ok || r.at != blob_.size()) {
        error = "truncated scene pack";
        return false;
    }
    return true;
}

void Pack::Upload() {
    for (Mesh& mesh : meshes_) {
        glGenBuffers(1, &mesh.vbo);
        glBindBuffer(GL_ARRAY_BUFFER, mesh.vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)mesh.vertex_count * mesh.Stride(), mesh.vertices, GL_STATIC_DRAW);
        glGenBuffers(1, &mesh.ibo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mesh.ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)mesh.index_count * 2, mesh.indices, GL_STATIC_DRAW);
    }
}

const Mesh* Pack::FindMesh(const char* name) const {
    for (const Mesh& mesh : meshes_)
        if (mesh.name == name) return &mesh;
    return nullptr;
}

const Skeleton* Pack::FindSkeleton(const char* name) const {
    for (const Skeleton& skeleton : skeletons_)
        if (skeleton.name == name) return &skeleton;
    return nullptr;
}

const Clip* Pack::FindClip(const char* name) const {
    for (const Clip& clip : clips_)
        if (clip.name == name) return &clip;
    return nullptr;
}

bool LoadTexture(AAssetManager* assets, const char* name, Texture& texture, std::string& error) {
    std::vector<uint8_t> blob;
    std::string path = std::string("bench/") + name + ".ogtx";
    if (!ReadAsset(assets, path.c_str(), blob)) {
        error = "missing asset " + path;
        return false;
    }
    Reader r{blob.data(), blob.size()};
    const uint8_t* magic = r.Take(4);
    if (!magic || memcmp(magic, "OGTX", 4) != 0 || r.U32() != 1) {
        error = "bad texture " + path;
        return false;
    }
    texture.width = (int)r.U32();
    texture.height = (int)r.U32();
    uint32_t levels = r.U32();
    texture.levels.clear();
    for (uint32_t i = 0; i < levels; ++i) {
        Texture::Level level;
        level.width = (int)r.U32();
        level.height = (int)r.U32();
        uint32_t size = r.U32();
        const uint8_t* p = r.Take(size);
        if (p) level.data.assign(p, p + size);
        texture.levels.push_back(std::move(level));
    }
    if (!r.ok) {
        error = "truncated texture " + path;
        return false;
    }
    return true;
}

void UploadTexture(Texture& texture, bool repeat) {
    glGenTextures(1, &texture.id);
    glBindTexture(GL_TEXTURE_2D, texture.id);
    for (size_t i = 0; i < texture.levels.size(); ++i) {
        const Texture::Level& level = texture.levels[i];
        glCompressedTexImage2D(GL_TEXTURE_2D, (GLint)i, GL_ETC1_RGB8_OES, level.width, level.height, 0,
                               (GLsizei)level.data.size(), level.data.data());
    }
    bool mips = texture.levels.size() > 1;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mips ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mips ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, repeat ? GL_REPEAT : GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, repeat ? GL_REPEAT : GL_CLAMP_TO_EDGE);
}

}  // namespace bench
