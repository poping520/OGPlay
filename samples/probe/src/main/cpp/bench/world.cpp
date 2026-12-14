// Static megacity layout: towers on a block grid, plaza, spire, elevated lanes and street props,
// merged into per-chunk static batches at load time.
#include <stdio.h>

#include <algorithm>

#include "scene.h"

namespace bench {

namespace {

constexpr int kBlocks = 12;
constexpr float kPitch = 130.0f;
constexpr float kBlockSize = 100.0f;
constexpr int kChunks = kBlocks / 2;

float BlockCenter(int i) {
    return -715.0f + kPitch * (float)i;
}

bool IsPlaza(int i, int j) {
    return (i == 5 || i == 6) && (j == 5 || j == 6);
}

bool IsSpire(int i, int j) {
    return i == 7 && j == 4;
}

Mat4 Place(Vec3 position, float yaw, Vec3 scale = V3(1, 1, 1)) {
    return Compose(position, QAxis(V3(0, 1, 0), yaw), scale);
}

int8_t Quantize(float v) {
    return (int8_t)lrintf(Clamp(v, -1.0f, 1.0f) * 127.0f);
}

}  // namespace

int MaterialFromName(const std::string& name) {
    if (name.compare(0, 6, "facade") == 0 && name.size() == 7) return kMatFacade0 + (name[6] - '0');
    return kMatPalette;
}

Vec3 Lane::Eval(float s, Vec3* tangent) const {
    s = fmodf(s, total);
    if (s < 0) s += total;
    size_t i = (size_t)(std::upper_bound(lengths.begin(), lengths.end(), s) - lengths.begin());
    if (i == 0) i = 1;
    if (i >= points.size()) i = points.size() - 1;
    Vec3 a = points[i - 1], b = points[i];
    float span = lengths[i] - lengths[i - 1];
    float t = span > 0 ? (s - lengths[i - 1]) / span : 0;
    if (tangent) *tangent = Normalize(b - a);
    return Lerp(a, b, t);
}

static Lane MakeLane(float x0, float z0, float x1, float z1, float height, int direction) {
    const float r = 26.0f;
    Lane lane;

    struct Corner {
        float cx, cz, start;
    } corners[4] = {
        {x1 - r, z0 + r, -kPi * 0.5f}, {x1 - r, z1 - r, 0.0f}, {x0 + r, z1 - r, kPi * 0.5f}, {x0 + r, z0 + r, kPi}};

    for (const Corner& c : corners) {
        for (int k = 0; k <= 6; ++k) {
            float a = c.start + (kPi * 0.5f) * (float)k / 6.0f;
            lane.points.push_back(V3(c.cx + cosf(a) * r, height, c.cz + sinf(a) * r));
        }
    }
    if (direction < 0) std::reverse(lane.points.begin(), lane.points.end());
    lane.points.push_back(lane.points.front());
    lane.lengths.push_back(0);
    for (size_t i = 1; i < lane.points.size(); ++i)
        lane.lengths.push_back(lane.lengths.back() + Length(lane.points[i] - lane.points[i - 1]));
    lane.total = lane.lengths.back();
    return lane;
}

void World::AddToBatch(int chunk, int material, const Mesh& mesh, const Submesh& sub, const Mat4& model, uint8_t seed) {
    int& current = batch_index_[chunk * kMatCount + material];
    if (current < 0 || batches[current].vertices.size() + sub.count > 65535) {
        current = (int)batches.size();
        StaticBatch batch;
        batch.material = material;
        batch.lo = V3(1e9f, 1e9f, 1e9f);
        batch.hi = V3(-1e9f, -1e9f, -1e9f);
        batches.push_back(std::move(batch));
    }
    StaticBatch& batch = batches[current];
    // Copy the submesh's referenced vertices, remapping indices.
    std::vector<int> remap(mesh.vertex_count, -1);
    const Vertex* source = mesh.StaticVertices();
    for (uint32_t i = 0; i < sub.count; ++i) {
        uint16_t index = mesh.indices[sub.first + i];
        if (remap[index] < 0) {
            remap[index] = (int)batch.vertices.size();
            Vertex v = source[index];
            Vec3 p = TransformPoint(model, V3(v.px, v.py, v.pz));
            Vec3 n = Normalize(TransformDir(model, V3(v.nx / 127.0f, v.ny / 127.0f, v.nz / 127.0f)));
            v.px = p.x, v.py = p.y, v.pz = p.z;
            v.nx = Quantize(n.x), v.ny = Quantize(n.y), v.nz = Quantize(n.z);
            v.seed = seed;
            batch.vertices.push_back(v);
            batch.lo = V3(fminf(batch.lo.x, p.x), fminf(batch.lo.y, p.y), fminf(batch.lo.z, p.z));
            batch.hi = V3(fmaxf(batch.hi.x, p.x), fmaxf(batch.hi.y, p.y), fmaxf(batch.hi.z, p.z));
        }
        batch.indices.push_back((uint16_t)remap[index]);
    }
}

static int ChunkOf(Vec3 p) {
    int i = (int)floorf((p.x + 780.0f) / kPitch), j = (int)floorf((p.z + 780.0f) / kPitch);
    i = i < 0 ? 0 : (i >= kBlocks ? kBlocks - 1 : i);
    j = j < 0 ? 0 : (j >= kBlocks ? kBlocks - 1 : j);
    return (i / 2) * kChunks + (j / 2);
}

void World::Build(const Pack& pack) {
    Rng rng(0x51c17e5u);
    batch_index_.assign(kChunks * kChunks * kMatCount, -1);
    plaza_center = V3(0, 0.3f, 0);
    spire_pos = V3(BlockCenter(7), 0, BlockCenter(4));

    // Tower variants sorted by height.
    std::vector<const Mesh*> variants;
    for (int i = 0; i < 10; ++i) {
        char name[16];
        snprintf(name, sizeof(name), "tower%d", i);
        if (const Mesh* mesh = pack.FindMesh(name)) variants.push_back(mesh);
    }
    std::sort(variants.begin(), variants.end(), [](const Mesh* a, const Mesh* b) { return a->hi.y < b->hi.y; });

    for (int i = 0; i < kBlocks; ++i) {
        for (int j = 0; j < kBlocks; ++j) {
            if (IsPlaza(i, j) || IsSpire(i, j)) continue;
            Vec3 block = V3(BlockCenter(i), 0, BlockCenter(j));
            float downtown = 1.0f - Saturate(Length(block - V3(80, 0, -80)) / 760.0f);
            for (int lot = 0; lot < 4; ++lot) {
                if (rng.Unit() > 0.86f) continue;
                Vec3 pos = block + V3((lot & 1) ? 25.0f : -25.0f, 0.25f, (lot & 2) ? 25.0f : -25.0f);
                float pick = Saturate(downtown * 1.05f + rng.Range(-0.3f, 0.25f));
                const Mesh* mesh = variants[(size_t)(pick * (float)(variants.size() - 1) + 0.5f)];
                float yaw = (float)rng.Int(4) * kPi * 0.5f;
                Tower tower;
                tower.mesh = mesh;
                tower.model = Place(pos, yaw);
                Vec3 a = TransformPoint(tower.model, mesh->lo), b = TransformPoint(tower.model, mesh->hi);
                tower.lo = V3(fminf(a.x, b.x), a.y, fminf(a.z, b.z));
                tower.hi = V3(fmaxf(a.x, b.x), b.y, fmaxf(a.z, b.z));
                uint8_t seed = (uint8_t)rng.Int(256);
                for (const Submesh& sub : mesh->submeshes)
                    AddToBatch(ChunkOf(pos), MaterialFromName(sub.material), *mesh, sub, tower.model, seed);
                towers.push_back(tower);
            }
        }
    }

    // Elevated traffic lanes above the road grid.
    struct LaneSpec {
        float x0, z0, x1, z1, h;
        int dir;
    } specs[] = {{-390, -390, 390, 390, 36, 1},  {-390, -390, 390, 390, 46, -1}, {-130, -520, 520, 130, 72, 1},
                 {-650, -130, 130, 650, 72, -1}, {-520, -520, 520, 520, 104, 1}, {-260, -260, 260, 260, 118, -1},
                 {-650, -650, 650, 650, 140, 1}, {-130, -390, 390, 390, 165, -1}};

    for (const LaneSpec& s : specs)
        lanes.push_back(MakeLane(s.x0, s.z0, s.x1, s.z1, s.h, s.dir));

    const Mesh* skyway = pack.FindMesh("skyway");
    const Mesh* pylon = pack.FindMesh("pylon");
    const Mesh* lamp = pack.FindMesh("lamp");
    const Mesh* kiosk = pack.FindMesh("kiosk");
    const Mesh* vent = pack.FindMesh("vent");
    const Mesh* frame = pack.FindMesh("holo_frame");
    const Mesh* barrier = pack.FindMesh("barrier");
    auto add_prop = [&](const Mesh* mesh, const Mat4& model) {
        for (const Submesh& sub : mesh->submeshes)
            AddToBatch(ChunkOf(V3(model.m[12], 0, model.m[14])), MaterialFromName(sub.material), *mesh, sub, model, 0);
    };

    // Skyway decks under the lowest lane, with support pylons.
    const Lane& deck_lane = lanes[0];
    for (float s = 20.0f; s < deck_lane.total; s += 40.0f) {
        Vec3 tangent;
        Vec3 p = deck_lane.Eval(s, &tangent);
        if (fabsf(tangent.x) > 0.02f && fabsf(tangent.z) > 0.02f) continue;  // Corners stay open.
        float yaw = atan2f(tangent.x, tangent.z);
        add_prop(skyway, Place(p - V3(0, 2.0f, 0), yaw));
        if (((int)(s / 40.0f)) % 2 == 0) add_prop(pylon, Place(p - V3(0, 4.9f, 0), yaw, V3(1, p.y - 4.9f, 1)));
    }

    // Plaza props and lights.
    Rng props(0x9a2a);
    for (int k = 0; k < 16; ++k) {
        float a = (float)k / 16.0f * kTau + 0.1f;
        Vec3 p = V3(cosf(a) * 92.0f, 0.3f, sinf(a) * 92.0f);
        float yaw = atan2f(-p.x, -p.z);
        add_prop(lamp, Place(p, yaw));
        lamps.push_back({p + V3(sinf(yaw) * 2.1f, 8.55f, cosf(yaw) * 2.1f), yaw, 0});
        Vec3 color = (k % 3 == 0) ? V3(0.3f, 0.85f, 1.0f) : V3(1.0f, 0.82f, 0.6f);
        lights.push_back({lamps.back().pos, 24.0f, color, 1.0f});
    }
    static const Vec3 kAdColors[] = {{1.0f, 0.2f, 0.75f}, {0.2f, 0.9f, 1.0f}, {1.0f, 0.6f, 0.15f}, {0.6f, 0.3f, 1.0f}};
    for (int k = 0; k < 8; ++k) {
        float a = (float)k / 8.0f * kTau + 0.35f;
        Vec3 p = V3(cosf(a) * 58.0f, 0.3f, sinf(a) * 58.0f);
        float yaw = atan2f(-p.x, -p.z);
        add_prop(frame, Place(p, yaw));
        holograms.push_back({p + V3(0, 6.0f, 0), yaw, 0});
        lights.push_back({p + V3(sinf(yaw) * 2.0f, 6.0f, cosf(yaw) * 2.0f), 26.0f, kAdColors[k & 3], 1.0f});
    }
    for (int k = 0; k < 6; ++k) {
        float a = (float)k / 6.0f * kTau + 0.9f;
        Vec3 p = V3(cosf(a) * 30.0f, 0.3f, sinf(a) * 30.0f);
        float yaw = atan2f(-p.x, -p.z);
        add_prop(kiosk, Place(p, yaw));
        lights.push_back({p + V3(sinf(yaw) * 2.4f, 3.2f, cosf(yaw) * 2.4f), 13.0f, V3(1.0f, 0.65f, 0.3f), 1.0f});
    }
    for (int k = 0; k < 12; ++k) {
        Vec3 p = k < 6
                     ? V3(props.Range(-100, 100), 0.3f, props.Range(-100, 100))
                     : V3(BlockCenter(props.Int(12)) + 56.0f, 0.0f, BlockCenter(props.Int(12)) + props.Range(-40, 40));
        if (k < 6 && Length(p) < 40.0f) p = p * (60.0f / Length(p));
        add_prop(vent, Place(p, props.Range(0, kTau)));
        vents.push_back({p + V3(0, 4.8f, 0), 0, k});
    }
    for (int k = 0; k < 40; ++k) {
        float a = (float)k / 40.0f * kTau;
        Vec3 p = V3(cosf(a) * 112.0f, 0.3f, sinf(a) * 112.0f);
        if (fabsf(p.x) < 14.0f || fabsf(p.z) < 14.0f) continue;  // Plaza entrances.
        add_prop(barrier, Place(p, atan2f(p.x, p.z) + kPi * 0.5f));
    }
    lights.push_back({spire_pos + V3(50, 34, 0), 70.0f, V3(1.0f, 0.15f, 0.7f), 1.0f});
    lights.push_back({spire_pos + V3(-50, 34, 0), 70.0f, V3(0.2f, 0.9f, 1.0f), 1.0f});
    lights.push_back({spire_pos + V3(0, 34, 50), 70.0f, V3(1.0f, 0.15f, 0.7f), 1.0f});
    lights.push_back({spire_pos + V3(0, 34, -50), 70.0f, V3(0.2f, 0.9f, 1.0f), 1.0f});

    // Street-level neon at tower bases near downtown, and wall holograms on tall towers.
    static const Vec3 kNeon[] = {{0.15f, 0.9f, 1.0f}, {1.0f, 0.15f, 0.75f}, {1.0f, 0.55f, 0.15f},
                                 {0.6f, 0.25f, 1.0f}, {0.25f, 1.0f, 0.45f}, {1.0f, 0.1f, 0.15f}};
    std::vector<int> order(towers.size());
    for (size_t i = 0; i < order.size(); ++i)
        order[i] = (int)i;
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        return Length((towers[a].lo + towers[a].hi) * 0.5f) < Length((towers[b].lo + towers[b].hi) * 0.5f);
    });
    for (int k = 0; k < (int)order.size() && (int)lights.size() < kLights - 6; ++k) {
        const Tower& t = towers[order[k]];
        lights.push_back({V3(t.hi.x + 2.0f, 6.0f, (t.lo.z + t.hi.z) * 0.5f), 32.0f, kNeon[k % 6], 1.0f});
    }
    for (int k = 0; k < 5; ++k) {
        Vec3 tangent;
        lights.push_back({deck_lane.Eval(deck_lane.total * (0.1f + 0.2f * (float)k), &tangent) + V3(0, 1.5f, 0), 34.0f,
                          V3(0.2f, 0.85f, 1.0f), 1.0f});
    }
    while ((int)lights.size() < kLights)
        lights.push_back({V3(0, -100, 0), 1.0f, V3(0, 0, 0), 0.0f});
    lights[kLights - 1] = {V3(0, -100, 0), 60.0f, V3(1.0f, 0.55f, 0.2f), 0.0f};  // Explosion flash.

    for (int k = 0, placed = 0; k < (int)order.size() && placed < kHolograms - 8; ++k) {
        const Tower& t = towers[order[k]];
        if (t.hi.y < 110.0f || (k % 2)) continue;
        int side = Hash((uint32_t)k) % 4;
        Vec3 c = (t.lo + t.hi) * 0.5f;
        float h = t.hi.y * (0.35f + 0.25f * (float)(Hash((uint32_t)k * 7u) % 100) / 100.0f);
        Vec3 p;
        float yaw;
        if (side == 0)
            p = V3(t.hi.x + 1.0f, h, c.z), yaw = kPi * 0.5f;
        else if (side == 1)
            p = V3(t.lo.x - 1.0f, h, c.z), yaw = -kPi * 0.5f;
        else if (side == 2)
            p = V3(c.x, h, t.hi.z + 1.0f), yaw = 0.0f;
        else
            p = V3(c.x, h, t.lo.z - 1.0f), yaw = kPi;
        holograms.push_back({p, yaw, 1});
        ++placed;
        if (sparks.size() < 6) sparks.push_back({V3(p.x, h + 30.0f, p.z), yaw, 0});
    }

    // Ground: asphalt street plane, then raised pavement slabs for blocks and the plaza.
    auto quad = [&](Vec3 a, Vec3 b, Vec3 c, Vec3 d, Vec3 n) {
        uint16_t base = (uint16_t)ground_vertices.size();
        for (Vec3 p : {a, b, c, d}) {
            Vertex v = {};
            v.px = p.x, v.py = p.y, v.pz = p.z;
            v.nx = Quantize(n.x), v.ny = Quantize(n.y), v.nz = Quantize(n.z);
            v.ao = 255, v.a = 255;
            ground_vertices.push_back(v);
        }
        for (int k : {0, 1, 2, 0, 2, 3})
            ground_indices.push_back((uint16_t)(base + k));
    };
    auto range = [&](uint32_t first, bool pavement) {
        GroundRange r;
        r.first = first;
        r.count = (uint32_t)ground_indices.size() - first;
        r.lo = V3(1e9f, 0, 1e9f);
        r.hi = V3(-1e9f, 0.3f, -1e9f);
        for (uint32_t k = first; k < first + r.count; ++k) {
            const Vertex& v = ground_vertices[ground_indices[k]];
            r.lo = V3(fminf(r.lo.x, v.px), 0, fminf(r.lo.z, v.pz));
            r.hi = V3(fmaxf(r.hi.x, v.px), 0.3f, fmaxf(r.hi.z, v.pz));
        }
        r.pavement = pavement;
        ground_ranges.push_back(r);
    };
    const int tiles = 8;
    const float extent = 860.0f, tile = extent * 2.0f / tiles;
    for (int x = 0; x < tiles; ++x)
        for (int z = 0; z < tiles; ++z) {
            uint32_t first = (uint32_t)ground_indices.size();
            float x0 = -extent + tile * x, z0 = -extent + tile * z;
            quad(V3(x0, 0, z0), V3(x0, 0, z0 + tile), V3(x0 + tile, 0, z0 + tile), V3(x0 + tile, 0, z0), V3(0, 1, 0));
            range(first, false);
        }
    auto slab = [&](Vec3 c, float half, float top) {
        Vec3 lo = V3(c.x - half, 0, c.z - half), hi = V3(c.x + half, top, c.z + half);
        quad(V3(lo.x, top, lo.z), V3(lo.x, top, hi.z), V3(hi.x, top, hi.z), V3(hi.x, top, lo.z), V3(0, 1, 0));
        quad(V3(lo.x, 0, lo.z), V3(lo.x, top, lo.z), V3(hi.x, top, lo.z), V3(hi.x, 0, lo.z), V3(0, 0, -1));
        quad(V3(hi.x, 0, hi.z), V3(hi.x, top, hi.z), V3(lo.x, top, hi.z), V3(lo.x, 0, hi.z), V3(0, 0, 1));
        quad(V3(lo.x, 0, hi.z), V3(lo.x, top, hi.z), V3(lo.x, top, lo.z), V3(lo.x, 0, lo.z), V3(-1, 0, 0));
        quad(V3(hi.x, 0, lo.z), V3(hi.x, top, lo.z), V3(hi.x, top, hi.z), V3(hi.x, 0, hi.z), V3(1, 0, 0));
    };
    for (int ci = 0; ci < kChunks; ++ci)
        for (int cj = 0; cj < kChunks; ++cj) {
            uint32_t first = (uint32_t)ground_indices.size();
            for (int i = ci * 2; i < ci * 2 + 2; ++i)
                for (int j = cj * 2; j < cj * 2 + 2; ++j)
                    if (!IsPlaza(i, j)) slab(V3(BlockCenter(i), 0, BlockCenter(j)), kBlockSize * 0.5f, 0.25f);
            if (ground_indices.size() > first) range(first, true);
        }
    uint32_t first = (uint32_t)ground_indices.size();
    slab(V3(0, 0, 0), 116.0f, 0.3f);
    range(first, true);

    for (size_t i = 0; i < towers.size(); ++i) {
        int x0 = (int)((towers[i].lo.x + 800.0f) / kCell), x1 = (int)((towers[i].hi.x + 800.0f) / kCell);
        int z0 = (int)((towers[i].lo.z + 800.0f) / kCell), z1 = (int)((towers[i].hi.z + 800.0f) / kCell);
        for (int x = std::max(x0, 0); x <= std::min(x1, kGrid - 1); ++x)
            for (int z = std::max(z0, 0); z <= std::min(z1, kGrid - 1); ++z)
                grid[x * kGrid + z].push_back((int)i);
    }
}

void World::Overlapping(Vec3 lo, Vec3 hi, std::vector<int>& out) const {
    out.clear();
    int x0 = (int)((lo.x + 800.0f) / kCell), x1 = (int)((hi.x + 800.0f) / kCell);
    int z0 = (int)((lo.z + 800.0f) / kCell), z1 = (int)((hi.z + 800.0f) / kCell);
    for (int x = std::max(x0, 0); x <= std::min(x1, kGrid - 1); ++x)
        for (int z = std::max(z0, 0); z <= std::min(z1, kGrid - 1); ++z)
            for (int index : grid[x * kGrid + z])
                if (std::find(out.begin(), out.end(), index) == out.end()) out.push_back(index);
}

}  // namespace bench
