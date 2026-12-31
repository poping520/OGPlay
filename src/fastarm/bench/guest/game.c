// A small fixed-point game frame, compiled twice like mixed.c: structures, many medium functions, calls through
// function pointers, data-dependent branches and a few hot loops. Guest-visible memory holds only 32-bit values
// and indices, never pointers, so both builds compute the same result.
#include <stdint.h>

#ifndef GUEST
#define GUEST(name) name
#endif
#undef NOINLINE
#define NOINLINE __attribute__((noinline))

enum {
    kEntities = 96,
    kGrid = 32,
    kParticles = 128,
    kPath = 256,
    kCommands = 192,
    kScreen = 64,
    kBones = 24,
    kNone = 0xFFFF
};

typedef struct {
    int32_t x, y, z;
} Vec;

typedef struct {
    Vec position, velocity;
    int32_t angle, spin;
    int16_t health, armor;
    uint16_t next, target;
    uint8_t kind, state, team, timer;
    uint32_t flags;
    int32_t cooldown, speed, radius;
    uint32_t score, script;
} Entity;

typedef struct {
    int32_t x, y, dx, dy;
    int16_t life;
    uint8_t color, size;
} Particle;

typedef struct {
    uint32_t key;
    uint16_t entity, layer;
} Command;

typedef struct {
    int32_t frame, weight;
    int16_t rotation[4];
    Vec offset;
    int32_t parent;
} Bone;

typedef struct {
    uint16_t cost, parent, heap_index;
    uint8_t closed, wall;
} Node;

typedef struct {
    uint32_t seed, frame, hash, spawned, killed;
    Vec camera;
    uint16_t cells[kGrid * kGrid];
    Entity entities[kEntities];
    Particle particles[kParticles];
    uint32_t particle_head;
    Command commands[kCommands];
    uint32_t command_count;
    Bone bones[kBones];
    Node nodes[kPath];
    uint16_t heap[kPath + 1];
    uint32_t heap_size;
    int32_t stack[16];
    uint32_t script[128];
    int16_t sine[256];
    uint8_t map[kGrid * kGrid];
    uint8_t tiles[16 * 64];
    uint16_t palette[256];
    uint16_t screen[kScreen * kScreen];
} World;

_Static_assert(sizeof(World) <= 0x8000, "World");
typedef void (*Behaviour)(World*, Entity*, uint32_t);

static inline uint32_t Random(World* w) {
    w->seed = w->seed * 1664525u + 1013904223u;
    return w->seed >> 8;
}

static inline int32_t Multiply(int32_t a, int32_t b) {
    return (int32_t)(((int64_t)a * b) >> 16);
}

static inline int32_t Absolute(int32_t v) {
    return v < 0 ? -v : v;
}

static inline int32_t Clamp(int32_t v, int32_t low, int32_t high) {
    return v < low ? low : v > high ? high : v;
}

static inline int32_t Sine(const World* w, int32_t angle) {
    return w->sine[(angle >> 8) & 255];
}

static NOINLINE int32_t Length(int32_t x, int32_t y) {
    x = Absolute(x);
    y = Absolute(y);
    return x > y ? x + (y >> 1) - (y >> 3) : y + (x >> 1) - (x >> 3);
}

static NOINLINE uint32_t CellOf(const Vec* p) {
    const int32_t x = Clamp(p->x >> 18, 0, kGrid - 1);
    const int32_t y = Clamp(p->y >> 18, 0, kGrid - 1);
    return (uint32_t)(y * kGrid + x);
}

static NOINLINE void Emit(World* w, int32_t x, int32_t y, uint32_t count, uint32_t color) {
    while (count-- != 0) {
        Particle* p = &w->particles[w->particle_head];
        w->particle_head = (w->particle_head + 1) & (kParticles - 1);
        const uint32_t r = Random(w);
        p->x = x;
        p->y = y;
        p->dx = (int32_t)(r & 0x3FFF) - 0x2000;
        p->dy = (int32_t)((r >> 10) & 0x3FFF) - 0x3000;
        p->life = (int16_t)(8 + (r & 31));
        p->color = (uint8_t)(color + (r & 7));
        p->size = (uint8_t)(1 + ((r >> 5) & 3));
    }
}

static NOINLINE void Spawn(World* w, Entity* e) {
    const uint32_t r = Random(w);
    const uint32_t q = Random(w);
    e->position.x = (int32_t)(r & 0x7FFFFF);
    e->position.y = (int32_t)(q & 0x7FFFFF);
    e->position.z = (int32_t)((r >> 3) & 0xFFFF);
    e->velocity.x = (int32_t)(q & 0xFFFF) - 0x8000;
    e->velocity.y = (int32_t)(r & 0xFFFF) - 0x8000;
    e->velocity.z = 0;
    e->angle = (int32_t)(q >> 4) & 0xFFFF;
    e->spin = (int32_t)(r & 1023) - 512;
    e->health = (int16_t)(60 + (q & 63));
    e->armor = (int16_t)(r & 15);
    e->target = kNone;
    e->kind = (uint8_t)((r >> 12) & 7);
    e->state = 0;
    e->team = (uint8_t)((q >> 13) & 3);
    e->timer = (uint8_t)(r >> 16);
    e->flags = 1u | ((q >> 2) & 0xF0);
    e->cooldown = (int32_t)(q & 31);
    e->speed = 0x1800 + (int32_t)(r & 0xFFF);
    e->radius = 0x8000 + (int32_t)(q & 0x7FFF);
    e->script = (r >> 7) & 3;
    w->spawned++;
}

static NOINLINE void Damage(World* w, Entity* e, int32_t amount, uint32_t source) {
    if ((e->flags & 1) == 0) return;
    if ((e->flags & 0x10) != 0) amount -= amount >> 2;
    amount -= e->armor;
    if (amount <= 0) {
        e->flags |= 0x100;
        return;
    }
    e->health = (int16_t)(e->health - amount);
    if (e->armor > 0 && (Random(w) & 3) == 0) e->armor--;
    if (e->health <= 0) {
        e->flags &= ~1u;
        e->timer = 12;
        w->killed++;
        if (source < kEntities) w->entities[source].score += 10u + e->kind * 5u;
        Emit(w, e->position.x, e->position.y, 6, 0xE0);
    } else {
        Emit(w, e->position.x, e->position.y, 1, 0x40);
        if (e->state < 2) e->state = 2;
    }
}

static NOINLINE uint32_t FindTarget(const World* w, const Entity* e, int32_t range) {
    uint32_t best = kNone;
    int32_t best_distance = range;
    const int32_t cx = Clamp(e->position.x >> 18, 1, kGrid - 2);
    const int32_t cy = Clamp(e->position.y >> 18, 1, kGrid - 2);
    for (int32_t y = cy - 1; y <= cy + 1; ++y) {
        for (int32_t x = cx - 1; x <= cx + 1; ++x) {
            uint32_t i = w->cells[y * kGrid + x];
            while (i != kNone) {
                const Entity* o = &w->entities[i];
                if (o->team != e->team && (o->flags & 1) != 0) {
                    const int32_t d = Length(o->position.x - e->position.x, o->position.y - e->position.y);
                    if (d < best_distance) {
                        best_distance = d;
                        best = i;
                    }
                }
                i = o->next;
            }
        }
    }
    return best;
}

static NOINLINE void Steer(const World* w, Entity* e, int32_t tx, int32_t ty, int32_t power) {
    const int32_t dx = tx - e->position.x;
    const int32_t dy = ty - e->position.y;
    const int32_t c = Sine(w, e->angle + 0x4000);
    const int32_t s = Sine(w, e->angle);
    const int32_t side = Multiply(dy, c * 4) - Multiply(dx, s * 4);
    const int32_t front = Multiply(dx, c * 4) + Multiply(dy, s * 4);
    if (side > 0x1000) {
        e->spin += 64;
    } else if (side < -0x1000) {
        e->spin -= 64;
    } else {
        e->spin -= e->spin >> 2;
    }
    e->spin = Clamp(e->spin, -1024, 1024);
    if (front > 0) {
        e->velocity.x += Multiply(c, power);
        e->velocity.y += Multiply(s, power);
    }
}

static NOINLINE void Wander(World* w, Entity* e, uint32_t id) {
    if (e->timer-- == 0) {
        e->spin = (int32_t)(Random(w) & 1023) - 512;
        e->timer = (uint8_t)(20 + (Random(w) & 31));
        if (((id + w->frame) & 3) == 0) e->state = 1;
    }
    e->velocity.x += Sine(w, e->angle + 0x4000) >> 4;
    e->velocity.y += Sine(w, e->angle) >> 4;
}

static NOINLINE void Chaser(World* w, Entity* e, uint32_t id) {
    if (e->target == kNone || (w->entities[e->target].flags & 1) == 0) {
        e->target = (uint16_t)FindTarget(w, e, 0x180000);
        if (e->target == kNone) {
            Wander(w, e, id);
            return;
        }
    }
    const Entity* t = &w->entities[e->target];
    Steer(w, e, t->position.x, t->position.y, e->speed);
    const int32_t d = Length(t->position.x - e->position.x, t->position.y - e->position.y);
    if (d < e->radius + t->radius && e->cooldown <= 0) {
        Damage(w, &w->entities[e->target], 18 + (e->speed >> 9), id);
        e->cooldown = 15;
    } else if (d > 0x200000) {
        e->target = kNone;
    }
}

static NOINLINE void Shooter(World* w, Entity* e, uint32_t id) {
    switch (e->state) {
    case 0: Wander(w, e, id); break;
    case 1:
        e->target = (uint16_t)FindTarget(w, e, 0x140000);
        e->state = e->target == kNone ? 0 : 2;
        break;
    case 2:
        if (e->target == kNone) {
            e->state = 1;
            break;
        }
        Steer(w, e, w->entities[e->target].position.x, w->entities[e->target].position.y, e->speed >> 1);
        if (e->cooldown <= 0) {
            Emit(w, e->position.x, e->position.y, 2, 0x80);
            if ((Random(w) & 3) != 0) Damage(w, &w->entities[e->target], 14, id);
            e->cooldown = 10 + (int32_t)(id & 7);
            if ((w->entities[e->target].flags & 1) == 0) e->state = 3;
        }
        break;
    default:
        e->velocity.x -= e->velocity.x >> 3;
        e->velocity.y -= e->velocity.y >> 3;
        if (e->timer-- == 0) e->state = 0;
        break;
    }
}

static NOINLINE void Healer(World* w, Entity* e, uint32_t id) {
    uint32_t weakest = kNone;
    int32_t lowest = 100;
    for (uint32_t i = id & 3; i < kEntities; i += 4) {
        const Entity* o = &w->entities[i];
        if (o->team == e->team && (o->flags & 1) != 0 && o->health < lowest) {
            lowest = o->health;
            weakest = i;
        }
    }
    if (weakest == kNone) {
        Wander(w, e, id);
        return;
    }
    Entity* o = &w->entities[weakest];
    Steer(w, e, o->position.x, o->position.y, e->speed);
    if (Length(o->position.x - e->position.x, o->position.y - e->position.y) < 0x100000) {
        o->health = (int16_t)Clamp(o->health + 3, 0, 120);
        e->score++;
    }
}

static NOINLINE void Turret(World* w, Entity* e, uint32_t id) {
    e->velocity.x = 0;
    e->velocity.y = 0;
    e->spin = 0x180;
    if (((w->frame + id) & 7) != 0) return;
    const int32_t s = Sine(w, e->angle);
    const int32_t c = Sine(w, e->angle + 0x4000);
    int32_t x = e->position.x;
    int32_t y = e->position.y;
    for (int32_t step = 0; step < 10; ++step) {
        x += c << 4;
        y += s << 4;
        const Vec p = {x, y, 0};
        const uint32_t cell = CellOf(&p);
        if (w->map[cell] == 15) break;
        const uint32_t i = w->cells[cell];
        if (i != kNone && w->entities[i].team != e->team) {
            Damage(w, &w->entities[i], 25 - step, id);
            break;
        }
    }
}

static NOINLINE void Bouncer(World* w, Entity* e, uint32_t id) {
    e->velocity.z -= 0x400;
    e->position.z += e->velocity.z;
    if (e->position.z < 0) {
        e->position.z = 0;
        e->velocity.z = -(e->velocity.z * 7 / 8);
        if (e->velocity.z < 0x800) e->velocity.z = 0x2000 + (int32_t)(Random(w) & 0xFFF);
        if ((id & 1) != 0) Emit(w, e->position.x, e->position.y, 1, 0x20);
    }
    Wander(w, e, id);
}

static NOINLINE void Thief(World* w, Entity* e, uint32_t id) {
    const uint32_t cell = CellOf(&e->position);
    uint32_t best = 0;
    uint32_t direction = 0;
    for (uint32_t k = 0; k < 4; ++k) {
        const uint32_t next = (cell + (k == 0   ? 1u
                                       : k == 1 ? (uint32_t)-1
                                       : k == 2 ? (uint32_t)kGrid
                                                : (uint32_t)-kGrid)) &
                              (kGrid * kGrid - 1);
        const uint32_t value = w->map[next] * 3u + ((Random(w) >> k) & 7);
        if (value > best) {
            best = value;
            direction = k;
        }
    }
    const int32_t push = e->speed;
    if (direction == 0) e->velocity.x += push;
    if (direction == 1) e->velocity.x -= push;
    if (direction == 2) e->velocity.y += push;
    if (direction == 3) e->velocity.y -= push;
    if (w->map[cell] > 4 && w->map[cell] < 15) {
        w->map[cell]--;
        e->score += 2;
    } else if (e->score > 40) {
        e->score -= 40;
        e->kind = (uint8_t)(id % 7);
    }
}

// A stack machine drives scripted entities.
static NOINLINE void Scripted(World* w, Entity* e, uint32_t id) {
    int32_t* sp = w->stack;
    uint32_t pc = e->script * 24;
    for (uint32_t budget = 40; budget != 0; --budget) {
        const uint32_t op = w->script[pc & 127];
        const int32_t argument = (int32_t)op >> 8;
        ++pc;
        switch (op & 0xF) {
        case 0: e->timer++; return;
        case 1: *sp++ = argument; break;
        case 2:
            sp--;
            sp[-1] += sp[0];
            break;
        case 3:
            sp--;
            sp[-1] -= sp[0];
            break;
        case 4:
            sp--;
            sp[-1] = Multiply(sp[-1], sp[0]);
            break;
        case 5: *sp++ = e->position.x >> 8; break;
        case 6: *sp++ = e->position.y >> 8; break;
        case 7: *sp++ = Sine(w, e->angle + argument); break;
        case 8: e->velocity.x += Clamp(*--sp, -0x2000, 0x2000); break;
        case 9: e->velocity.y += Clamp(*--sp, -0x2000, 0x2000); break;
        case 10:
            if (*--sp < 0) pc += (uint32_t)argument;
            break;
        case 11: *sp++ = (int32_t)((w->frame + id) & 15) - argument; break;
        case 12: e->spin = *--sp >> 4; break;
        case 13:
            *sp = sp[-1];
            sp++;
            break;
        case 14: *sp++ = e->health - argument; break;
        default: e->flags ^= 1u << (argument & 7) << 8; break;
        }
    }
}

static NOINLINE void Integrate(World* w, Entity* e) {
    e->velocity.x = Clamp(e->velocity.x - (e->velocity.x >> 5), -0x10000, 0x10000);
    e->velocity.y = Clamp(e->velocity.y - (e->velocity.y >> 5), -0x10000, 0x10000);
    Vec next = e->position;
    next.x += e->velocity.x;
    next.y += e->velocity.y;
    const uint32_t tile = w->map[CellOf(&next)];
    if (tile == 15) {
        e->velocity.x = -e->velocity.x;
        e->velocity.y = -(e->velocity.y >> 1);
        e->flags |= 0x200;
    } else {
        if (next.x < 0 || next.x > 0x7FFFFF) {
            e->velocity.x = -e->velocity.x;
            next.x = Clamp(next.x, 0, 0x7FFFFF);
        }
        if (next.y < 0 || next.y > 0x7FFFFF) {
            e->velocity.y = -e->velocity.y;
            next.y = Clamp(next.y, 0, 0x7FFFFF);
        }
        e->position.x = next.x;
        e->position.y = next.y;
        e->flags &= ~0x200u;
    }
    e->angle = (e->angle + e->spin) & 0xFFFF;
    if (e->cooldown > 0) e->cooldown--;
}

static NOINLINE void BuildGrid(World* w) {
    for (uint32_t i = 0; i < kGrid * kGrid; ++i)
        w->cells[i] = kNone;
    for (uint32_t i = 0; i < kEntities; ++i) {
        Entity* e = &w->entities[i];
        if ((e->flags & 1) == 0) continue;
        const uint32_t cell = CellOf(&e->position);
        e->next = w->cells[cell];
        w->cells[cell] = (uint16_t)i;
    }
}

static NOINLINE void Separate(Entity* a, Entity* b) {
    const int32_t dx = b->position.x - a->position.x;
    const int32_t dy = b->position.y - a->position.y;
    const int32_t reach = a->radius + b->radius;
    if (Absolute(dx) >= reach || Absolute(dy) >= reach) return;
    const int32_t push = (reach - Length(dx, dy)) >> 4;
    if (push <= 0) return;
    a->velocity.x += dx > 0 ? -push : push;
    b->velocity.x += dx > 0 ? push : -push;
    a->velocity.y += dy > 0 ? -push : push;
    b->velocity.y += dy > 0 ? push : -push;
    a->flags |= 0x400;
    b->flags |= 0x400;
}

static NOINLINE void Collide(World* w) {
    for (uint32_t cell = 0; cell < kGrid * (kGrid - 1) - 1; ++cell) {
        for (uint32_t i = w->cells[cell]; i != kNone; i = w->entities[i].next) {
            Entity* a = &w->entities[i];
            for (uint32_t j = a->next; j != kNone; j = w->entities[j].next)
                Separate(a, &w->entities[j]);
            for (uint32_t j = w->cells[cell + 1]; j != kNone; j = w->entities[j].next)
                Separate(a, &w->entities[j]);
            for (uint32_t j = w->cells[cell + kGrid]; j != kNone; j = w->entities[j].next)
                Separate(a, &w->entities[j]);
        }
    }
}

static NOINLINE void HeapPush(World* w, uint32_t node) {
    uint32_t i = ++w->heap_size;
    const uint32_t cost = w->nodes[node].cost;
    while (i > 1 && w->nodes[w->heap[i >> 1]].cost > cost) {
        w->heap[i] = w->heap[i >> 1];
        i >>= 1;
    }
    w->heap[i] = (uint16_t)node;
}

static NOINLINE uint32_t HeapPop(World* w) {
    const uint32_t top = w->heap[1];
    const uint32_t last = w->heap[w->heap_size--];
    const uint32_t cost = w->nodes[last].cost;
    uint32_t i = 1;
    for (;;) {
        uint32_t child = i * 2;
        if (child > w->heap_size) break;
        if (child < w->heap_size && w->nodes[w->heap[child + 1]].cost < w->nodes[w->heap[child]].cost) ++child;
        if (w->nodes[w->heap[child]].cost >= cost) break;
        w->heap[i] = w->heap[child];
        i = child;
    }
    w->heap[i] = (uint16_t)last;
    return top;
}

// Dijkstra over a 16 x 16 window of the map.
static NOINLINE uint32_t FindPath(World* w, uint32_t from, uint32_t to) {
    for (uint32_t i = 0; i < kPath; ++i) {
        Node* n = &w->nodes[i];
        n->cost = 0xFFFF;
        n->parent = kNone;
        n->closed = 0;
        n->wall = w->map[(i >> 4) * kGrid + (i & 15)] == 15;
    }
    w->heap_size = 0;
    w->nodes[from].cost = 0;
    HeapPush(w, from);
    while (w->heap_size != 0) {
        const uint32_t i = HeapPop(w);
        Node* n = &w->nodes[i];
        if (n->closed) continue;
        n->closed = 1;
        if (i == to) break;
        for (uint32_t k = 0; k < 4; ++k) {
            if (k == 0 && (i & 15) == 15) continue;
            if (k == 1 && (i & 15) == 0) continue;
            const uint32_t j = k == 0 ? i + 1 : k == 1 ? i - 1 : k == 2 ? i + 16 : i - 16;
            if (j >= kPath) continue;
            Node* m = &w->nodes[j];
            if (m->closed || m->wall) continue;
            const uint32_t cost = n->cost + 1u + w->map[(j >> 4) * kGrid + (j & 15)];
            if (cost < m->cost) {
                m->cost = (uint16_t)cost;
                m->parent = (uint16_t)i;
                if (w->heap_size < kPath) HeapPush(w, j);
            }
        }
    }
    uint32_t length = 0;
    for (uint32_t i = to; i != kNone && length < kPath; i = w->nodes[i].parent)
        ++length;
    return length * 31 + w->nodes[to].cost;
}

static NOINLINE void Animate(World* w) {
    for (uint32_t i = 0; i < kBones; ++i) {
        Bone* b = &w->bones[i];
        const int32_t t = (int32_t)((w->frame * 37 + i * 11) & 255);
        const int32_t s = Sine(w, t << 8);
        const int32_t c = Sine(w, (t << 8) + 0x4000);
        for (uint32_t k = 0; k < 4; ++k) {
            const int32_t goal = k & 1 ? s : c;
            b->rotation[k] = (int16_t)(b->rotation[k] + (((goal - b->rotation[k]) * (b->weight & 63)) >> 6));
        }
        Vec o = {Multiply(b->rotation[0] * 4, 0x18000), Multiply(b->rotation[1] * 4, 0x14000), b->rotation[2]};
        if (b->parent >= 0) {
            const Bone* p = &w->bones[b->parent];
            o.x += Multiply(p->offset.x, p->rotation[0] * 2) - Multiply(p->offset.y, p->rotation[1] * 2);
            o.y += Multiply(p->offset.x, p->rotation[1] * 2) + Multiply(p->offset.y, p->rotation[0] * 2);
            o.z += p->offset.z >> 1;
        }
        b->offset = o;
        b->frame = t;
    }
}

static NOINLINE void UpdateParticles(World* w) {
    for (uint32_t i = 0; i < kParticles; ++i) {
        Particle* p = &w->particles[i];
        if (p->life <= 0) continue;
        p->life--;
        p->x += p->dx;
        p->y += p->dy;
        p->dy += 0x180;
        if ((p->life & 3) == 0 && p->color != 0) p->color--;
        if (p->y > 0x7FFFFF) {
            p->y = 0x7FFFFF;
            p->dy = -(p->dy >> 1);
            p->dx -= p->dx >> 2;
        }
    }
}

static NOINLINE void Submit(World* w, uint32_t key, uint32_t entity, uint32_t layer) {
    if (w->command_count >= kCommands) return;
    Command* c = &w->commands[w->command_count++];
    c->key = key;
    c->entity = (uint16_t)entity;
    c->layer = (uint16_t)layer;
}

static NOINLINE void Cull(World* w) {
    w->command_count = 0;
    for (uint32_t i = 0; i < kEntities; ++i) {
        const Entity* e = &w->entities[i];
        const int32_t x = (e->position.x - w->camera.x) >> 14;
        const int32_t y = (e->position.y - w->camera.y - e->position.z) >> 14;
        if (x < -16 || y < -16 || x >= kScreen + 16 || y >= kScreen + 16) continue;
        const uint32_t layer = (e->flags & 1) == 0 ? 0 : e->kind == 4 ? 1 : 2;
        Submit(w, (layer << 24) | ((uint32_t)(y + 16) << 8) | e->kind, i, layer);
        if (e->health < 30 && layer != 0) Submit(w, 0x3000000u | (uint32_t)(y + 16), i, 3);
    }
}

static NOINLINE void SortCommands(Command* c, uint32_t count) {
    for (uint32_t gap = count >> 1; gap != 0; gap = gap == 2 ? 1 : gap * 5 / 11) {
        for (uint32_t i = gap; i < count; ++i) {
            const Command t = c[i];
            uint32_t j = i;
            while (j >= gap && c[j - gap].key > t.key) {
                c[j] = c[j - gap];
                j -= gap;
            }
            c[j] = t;
        }
    }
}

static NOINLINE void Blit(World* w, const uint8_t* tile, int32_t x, int32_t y, uint32_t tint) {
    int32_t x0 = x < 0 ? -x : 0;
    const int32_t x1 = x + 8 > kScreen ? kScreen - x : 8;
    const int32_t y0 = y < 0 ? -y : 0;
    const int32_t y1 = y + 8 > kScreen ? kScreen - y : 8;
    for (int32_t v = y0; v < y1; ++v) {
        uint16_t* out = &w->screen[(y + v) * kScreen + x + x0];
        for (int32_t u = x0; u < x1; ++u, ++out) {
            const uint32_t texel = tile[v * 8 + u];
            if (texel == 0) continue;
            const uint32_t color = w->palette[(texel + tint) & 255];
            *out = (uint16_t)(((color & 0xF7DE) >> 1) + ((*out & 0xF7DEu) >> 1));
        }
    }
}

static NOINLINE void DrawBar(World* w, int32_t x, int32_t y, int32_t value) {
    if (y < 0 || y >= kScreen) return;
    for (int32_t i = 0; i < 8; ++i) {
        if (x + i < 0 || x + i >= kScreen) continue;
        w->screen[y * kScreen + x + i] = i * 16 < value ? 0x07E0 : 0xF800;
    }
}

static NOINLINE void Render(World* w) {
    for (int32_t y = 0; y < kScreen; y += 8) {
        for (int32_t x = 0; x < kScreen; x += 8) {
            const uint32_t cell = (uint32_t)(((w->camera.y >> 17) + (y >> 3)) & 31) * kGrid +
                                  (uint32_t)(((w->camera.x >> 17) + (x >> 3)) & 31);
            Blit(w, &w->tiles[w->map[cell] * 64u], x, y, (w->frame >> 3) & 3);
        }
    }
    for (uint32_t i = 0; i < w->command_count; ++i) {
        const Command* c = &w->commands[i];
        const Entity* e = &w->entities[c->entity];
        const int32_t x = (e->position.x - w->camera.x) >> 14;
        const int32_t y = (e->position.y - w->camera.y - e->position.z) >> 14;
        switch (c->layer) {
        case 0: Blit(w, &w->tiles[64 * 13], x - 4, y - 4, 0); break;
        case 1: Blit(w, &w->tiles[64 * (8 + (w->frame & 3))], x - 4, y - 4, e->team * 16u); break;
        case 2:
            Blit(w, &w->tiles[64 * (uint32_t)e->kind], x - 4, y - 4, e->team * 16u + (uint32_t)(e->angle >> 14));
            break;
        default: DrawBar(w, x - 4, y - 6, e->health); break;
        }
    }
    for (uint32_t i = 0; i < kParticles; ++i) {
        const Particle* p = &w->particles[i];
        if (p->life <= 0) continue;
        const int32_t x = (p->x - w->camera.x) >> 14;
        const int32_t y = (p->y - w->camera.y) >> 14;
        if ((uint32_t)x < kScreen && (uint32_t)y < kScreen) w->screen[y * kScreen + x] = w->palette[p->color];
    }
}

static NOINLINE void MoveCamera(World* w) {
    const Entity* focus = &w->entities[(w->frame >> 5) % kEntities];
    w->camera.x += (focus->position.x - 0x80000 - w->camera.x) >> 3;
    w->camera.y += (focus->position.y - 0x80000 - w->camera.y) >> 3;
    w->camera.x = Clamp(w->camera.x, 0, 0x700000);
    w->camera.y = Clamp(w->camera.y, 0, 0x700000);
}

static NOINLINE uint32_t Checksum(const World* w) {
    uint32_t h = w->hash;
    for (uint32_t i = 0; i < kEntities; ++i) {
        const Entity* e = &w->entities[i];
        h = (h ^ (uint32_t)e->position.x) * 16777619u;
        h = ((h << 13) | (h >> 19)) + (uint32_t)e->position.y + e->score;
        h ^= (uint32_t)e->health << (i & 15);
    }
    for (uint32_t i = 0; i < kScreen * kScreen; i += 67)
        h = h * 33 + w->screen[i];
    return h;
}

static NOINLINE void Initialize(World* w, uint32_t seed) {
    uint32_t* words = (uint32_t*)w;
    for (uint32_t i = 0; i < sizeof(World) / 4; ++i)
        words[i] = 0;
    w->seed = seed;
    int32_t s = 0;
    int32_t c = 0x3FFF00;
    for (uint32_t i = 0; i < 256; ++i) {  // a rotation by 1/256 turn per step
        w->sine[i] = (int16_t)(s >> 8);
        s += Multiply(c, 1608);
        c -= Multiply(s, 1608);
    }
    for (uint32_t i = 0; i < kGrid * kGrid; ++i) {
        const uint32_t r = Random(w);
        w->map[i] = (uint8_t)((r & 7) == 0 ? 15 : (r >> 4) % 13);
    }
    for (uint32_t i = 0; i < sizeof(w->tiles); ++i)
        w->tiles[i] = (uint8_t)((i ^ (i >> 3) ^ (i >> 5)) * 29u & ((i & 9) == 9 ? 0 : 127));
    for (uint32_t i = 0; i < 256; ++i)
        w->palette[i] = (uint16_t)(i * 2113u + (i << 3));
    for (uint32_t i = 0; i < kEntities; ++i)
        Spawn(w, &w->entities[i]);
    for (uint32_t i = 0; i < kBones; ++i) {
        w->bones[i].parent = i == 0 ? -1 : (int32_t)((i - 1) >> 1);
        w->bones[i].weight = (int32_t)(8 + i * 2);
    }
#define OP(code, argument) (((uint32_t)(argument) << 8) | (code))
    const uint32_t program[] = {
        OP(5, 0), OP(1, 0x4000), OP(3, 0), OP(1, -0x800), OP(4, 0), OP(8, 0), OP(7, 0), OP(9, 0), OP(0, 0),
    };
    for (uint32_t i = 0; i < 128; ++i) {
        const uint32_t k = i % 24;
        const uint32_t variant = i / 24;
        uint32_t op = OP(0, 0);
        if (k < 9) op = program[k] + (k == 1 ? variant << 14 : 0);
        if (variant == 1 && k == 8) op = OP(11, 7);
        if (variant == 1 && k == 9) op = OP(10, 3);
        if (variant == 1 && k == 10) op = OP(6, 0);
        if (variant == 1 && k == 11) op = OP(13, 0);
        if (variant == 1 && k == 12) op = OP(12, 0);
        if (variant == 1 && k == 13) op = OP(14, 50);
        if (variant == 1 && k == 14) op = OP(10, 1);
        if (variant == 2 && k == 8) op = OP(1, 0x300);
        if (variant == 2 && k == 9) op = OP(7, 0x4000);
        if (variant == 2 && k == 10) op = OP(2, 0);
        if (variant == 2 && k == 11) op = OP(8, 0);
        if (variant == 3 && k == 8) op = OP(15, 3);
        w->script[i] = op;
    }
#undef OP
}

// One entity of one frame; entity 0 starts the frame. m holds a World set up by game_frames.
uint32_t GUEST(game_entity)(uint32_t i, uint32_t* m) {
    World* w = (World*)m;
    const Behaviour behaviours[8] = {Wander, Chaser, Shooter, Healer, Turret, Bouncer, Thief, Scripted};
    Entity* e = &w->entities[i];
    if (i == 0) {
        BuildGrid(w);
        w->frame++;
    }
    if ((e->flags & 1) != 0) {
        behaviours[e->kind & 7](w, e, i);
        Integrate(w, e);
    } else if (e->timer-- == 0) {
        Spawn(w, e);
    }
    return (uint32_t)e->position.x ^ (uint32_t)e->position.y;
}

// n frames; m needs sizeof(World) bytes, at most 32 KiB.
uint32_t GUEST(game_frames)(uint32_t n, uint32_t* m) {
    World* w = (World*)m;
    Initialize(w, 12345);
    while (n-- != 0) {
        for (uint32_t i = 0; i < kEntities; ++i)
            GUEST(game_entity)(i, m);
        Collide(w);
        if ((w->frame & 3) == 0) {
            // The guest draws the start first. Function argument evaluation order varies by compiler.
            const uint32_t from = Random(w) & 255;
            const uint32_t to = Random(w) & 255;
            w->hash += FindPath(w, from, to);
        }
        Animate(w);
        UpdateParticles(w);
        MoveCamera(w);
        Cull(w);
        SortCommands(w->commands, w->command_count);
        Render(w);
        w->hash = Checksum(w);
    }
    return w->hash ^ w->killed ^ (w->spawned << 16) ^ (uint32_t)w->bones[kBones - 1].offset.x;
}
