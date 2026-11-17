#include "motion_owner.h"
#include "host.h"
#include "layout.h"
#include "nvn_api.h"
#include "platform/platform.h"
#include <string.h>
#include <limits.h>
#include <stdlib.h>

// The supported game build exposes a player equipment component with generation-checked actor links.
// Selection follows those links and the equipment's model-binding parent; proximity is never an identity.
#define OWNER_MODELS 128
#define OWNER_ACTORS 22
typedef struct {
    uint64_t actor, link;
    uint32_t generation, kind;
} OwnerActor;
static struct {
    MotionOwner models[OWNER_MODELS];
    unsigned count;
    uint64_t frame, producer_frame, serial;
    int valid;
    MotionOwnerSnapshot cached;
    MotionOwnerSnapshot *published;
    unsigned capacity_misses;
    unsigned model_bind_failures;
} O;
static PlatMutex owner_lock = PLAT_MUTEX_INIT;
static PlatOnce owner_once = PLAT_ONCE_INIT;
static int owner_on, player_motion, world_only, expanded_player;

// The producer reads these guest fields to find each model and both of its shape
// buffers. Revalidate the observed bytes by page, including the links leading to
// them. Pose matrices live in the buffers and never enter this layout cache.
enum { OWNER_FIELDS = 8192, OWNER_FIELD_BYTES = 256 * 1024 };
typedef struct {
    uint64_t address;
    uint32_t offset, size;
} OwnerField;
static struct {
    OwnerField fields[OWNER_FIELDS];
    uint8_t bytes[OWNER_FIELD_BYTES];
    unsigned count, used;
    uint32_t mapping;
    int valid;
    uint64_t hits, rebuilds, time_ns;
} layout;
static __thread int recording_layout;
static int layout_on, layout_check, owner_trace;

static void layout_observe(uint64_t address, const void *src, size_t size) {
    if (!layout.valid || !address || !size) return;
    if (!src || layout.count == OWNER_FIELDS || size > OWNER_FIELD_BYTES - layout.used) {
        layout.valid = 0;
        return;
    }
    layout.fields[layout.count++] = (OwnerField){address, layout.used, (uint32_t)size};
    memcpy(layout.bytes + layout.used, src, size);
    layout.used += (unsigned)size;
}

static int field_order(const void *a, const void *b) {
    uint64_t x = ((const OwnerField *)a)->address, y = ((const OwnerField *)b)->address;
    return x < y ? -1 : x > y;
}

static void seal_layout(void) {
    recording_layout = 0;
    if (!layout.valid || layout.mapping != mem_map_gen()) {
        layout.valid = 0;
        return;
    }
    qsort(layout.fields, layout.count, sizeof *layout.fields, field_order);
    unsigned kept = 0;
    for (unsigned i = 0; i < layout.count; ++i) {
        OwnerField f = layout.fields[i];
        if (kept && layout.fields[kept - 1].address == f.address && layout.fields[kept - 1].size == f.size) {
            if (memcmp(layout.bytes + layout.fields[kept - 1].offset, layout.bytes + f.offset, f.size)) {
                layout.valid = 0;
                return;
            }
            continue;
        }
        layout.fields[kept++] = f;
    }
    layout.count = kept;
}

static int layout_matches(void) {
    if (!layout.valid || !layout.count || layout.mapping != mem_map_gen()) return 0;
    for (unsigned i = 0; i < layout.count;) {
        const OwnerField *first = layout.fields + i;
        uint64_t end = first->address + first->size;
        unsigned j = i + 1;
        while (j < layout.count && (first->address >> 12) == (layout.fields[j].address >> 12)) {
            uint64_t next = layout.fields[j].address + layout.fields[j].size;
            if (next > end) end = next;
            ++j;
        }
        size_t span = (size_t)(end - first->address);
        mem_kernel_access(first->address, span);
        if (!mem_read_hold(first->address, span)) return 0;
        int same = 1;
        while (i < j) {
            const OwnerField *f = layout.fields + i++;
            if (memcmp((const void *)(uintptr_t)f->address, layout.bytes + f->offset, f->size)) {
                same = 0;
                break;
            }
        }
        mem_read_release();
        if (!same) return 0;
    }
    return layout.mapping == mem_map_gen();
}

static void owner_init(void *unused) {
    (void)unused;
    owner_trace = rt_knob("SHIELD_TRACE", "0");
    layout_on = rt_knob("DRAW_VELOCITY", "1") && rt_knob("MOTION_LAYOUT_CACHE", "1");
    layout_check = layout_on && rt_knob("MOTION_LAYOUT_CHECK", "0");
    world_only = rt_knob("DRAW_VELOCITY_WORLD_ONLY", "0");
    expanded_player = rt_knob("DRAW_VELOCITY", "1");
    player_motion = rt_knob("PLAYER_MOTION", "1");
    owner_on = RT_V111 && rt_knob("SHIELD_MOTION", "1");
    if (rt_knob("MOTION_ARM_MARKER", "0"))
        rt_log("motion arm: owner %d original %d player %d rigid %d npc %d", owner_on, expanded_player,
               player_motion, expanded_player && rt_knob("DRAW_VELOCITY_RIGID", "1"),
               expanded_player && rt_knob("DRAW_VELOCITY_NPC", "1"));
}
int motion_owner_enabled(void) {
    plat_once(&owner_once, owner_init, NULL);
    return owner_on;
}
static int read_at(uint64_t a, void *out, size_t n) {
    if (!a || a > UINT64_MAX - n) return 0;
    mem_kernel_access(a, n);
    if (!mem_read_hold(a, n)) {
        if (recording_layout) layout.valid = 0;
        return 0;
    }
    memcpy(out, (const void *)(uintptr_t)a, n);
    mem_read_release();
    if (recording_layout) layout_observe(a, out, n);
    return 1;
}
static uint64_t ptr(uint64_t a) {
    uint64_t p = 0;
    return read_at(a, &p, sizeof p) ? p : 0;
}
static uint64_t field(uint64_t object, uint32_t offset) { return object ? ptr(object + offset) : 0; }

// Copy just the pointers from a contiguous guest array under a single mapping hold.
static int read_pointer_column(uint64_t address, unsigned count, unsigned stride, uint64_t *out) {
    if (!address || !count) return 0;
    size_t bytes = (size_t)(count - 1) * stride + sizeof *out;
    if (address > UINT64_MAX - bytes) return 0;
    mem_kernel_access(address, bytes);
    if (!mem_read_hold(address, bytes)) return 0;
    for (unsigned i = 0; i < count; ++i)
        memcpy(out + i, (const void *)(uintptr_t)(address + (size_t)i * stride), sizeof *out);
    mem_read_release();
    if (recording_layout)
        for (unsigned i = 0; i < count; ++i) layout_observe(address + (size_t)i * stride, out + i, sizeof *out);
    return 1;
}
static uint64_t component(uint64_t actor, uint32_t offset) { return field(field(actor, 0x270), offset); }
static uint64_t player_actor(void) {
    uint64_t p = field(ptr(MOD_MAIN_BASE + 0x4e371d0), 0x480);
    char name[sizeof "Player_Adult"];
    return p && read_at(field(p, 0x20), name, sizeof name) &&
        (!memcmp(name, "Player", sizeof "Player") || !memcmp(name, "Player_Adult", sizeof name) ||
         !memcmp(name, "Player_Child", sizeof name)) ? p : 0;
}
// Ocarina's player query follows this component to determine whether a recenter is blending.
int motion_owner_player_camera_interpolating(void) {
    uint64_t camera = component(player_actor(), 0x368);
    uint8_t blending;
    return camera && read_at(camera + 0x43c, &blending, sizeof blending) && blending == 1;
}
static int actor_link(uint64_t link, OwnerActor *out) {
    struct {
        uint64_t table;
        uint32_t generation, padding;
    } a, b;
    uint32_t generation, state;
    if (!link || !read_at(link + 8, &a, sizeof a) || !a.table || a.generation == UINT32_MAX ||
        !read_at(a.table + 0x48, &generation, 4) || generation != a.generation)
        return 0;
    uint64_t actor = field(a.table, 0x40);
    if (!actor || !read_at(actor + 0x2c, &state, 4) || (uint32_t)(state - 7) < 5) return 0;
    // Reject a slot replaced during the read. This is not a replacement for the game's actor locking:
    // unknown layouts and any observed disagreement fail closed, and runtime lifetime checks remain required.
    if (!read_at(link + 8, &b, sizeof b) || a.table != b.table || a.generation != b.generation ||
        !read_at(a.table + 0x48, &generation, 4) || generation != a.generation || field(a.table, 0x40) != actor)
        return 0;
    *out = (OwnerActor){actor, a.table, generation, 0};
    return 1;
}
static int parent_is_player(uint64_t actor, uint64_t player) {
    uint64_t seen[4] = {actor};
    for (unsigned depth = 0; depth < 4; ++depth) {
        uint64_t bind = component(actor, 0x18);
        OwnerActor parent;
        if (!bind || !actor_link(bind + 0x70, &parent)) return 0;
        if (parent.actor == player) return 1;
        for (unsigned i = 0; i <= depth; ++i)
            if (seen[i] == parent.actor) return 0;
        if (depth + 1 < 4) seen[depth + 1] = parent.actor;
        actor = parent.actor;
    }
    return 0;
}
// Equipped actors have different names from inventory items, shop displays and world props.
enum PlayerAge { NO_PLAYER, YOUNG_LINK, ADULT_LINK, EITHER_AGE };
typedef struct { uint64_t resource; enum PlayerAge age; } PlayerModel;

static unsigned equipment_kind(const char *name, enum PlayerAge age) {
    static const struct { const char *name; unsigned kind; } weapons[] = {
        {"Weapon_Sword_Kokiri", MOTION_SWORD}, {"Weapon_Sword_Master", MOTION_SWORD},
        {"Weapon_Sword_Giant", MOTION_SWORD}, {"Weapon_Sword_BrokenGiant", MOTION_SWORD},
        {"Weapon_Sword_Biggoron", MOTION_SWORD}, {"Weapon_Shield_Deku", MOTION_SHIELD},
        {"Weapon_Shield_Hylian", MOTION_SHIELD}, {"Weapon_Shield_Mirror", MOTION_SHIELD},
        {"Weapon_Sheath_Kokiri", MOTION_SHEATH}, {"Weapon_Sheath_070", MOTION_SHEATH},
        {"Weapon_Lsheath_059", MOTION_SHEATH}
    };
    if (!strncmp(name, "Weapon_", 7)) {
        for (unsigned i = 0; i < sizeof weapons / sizeof *weapons; ++i)
            if (!strcmp(name, weapons[i].name)) return weapons[i].kind;
        return age ? MOTION_TOOL : 0;
    }
    if (!age) return 0;
    if (!strncmp(name, "Armor_Child_", 12)) return age == ADULT_LINK ? 0 : MOTION_ARMOR;
    if (!strncmp(name, "Armor_Adult_", 12)) return age == YOUNG_LINK ? 0 : MOTION_ARMOR;
    // Item actors include trade and presentation items. Collect only the specific
    // live model attached to Link. A pickup with the same name has its own lifetime.
    if (!strncmp(name, "Item_", 5)) return MOTION_TOOL;
    if (!strcmp(name, "NormalArrow") || !strcmp(name, "Shootable_Hook") || !strcmp(name, "Shootable_HookLong") ||
        !strcmp(name, "Shootable_DekuSeed") || !strcmp(name, "Obj_DekuStick") || !strcmp(name, "Obj_DekuSeed") ||
        !strcmp(name, "Obj_DekuNut") || !strcmp(name, "Obj_Bomb") || !strcmp(name, "Obj_Bombchu")) return MOTION_TOOL;
    return 0;
}

static uint64_t model_resource(uint64_t model) {
    char tag[4];
    uint64_t resource = field(model, 0xd8);
    return read_at(resource, tag, sizeof tag) && !memcmp(tag, "FMDL", 4) ? resource : 0;
}

static int actor_name(uint64_t actor, char name[64]) {
    return read_at(field(actor, 0x20), name, 64) && memchr(name, 0, 64);
}

static int equipped_attachment(OwnerActor a, uint64_t player) {
    if (a.kind == MOTION_ARMOR) {
        // The caller verified a live equipment slot. Same-bone clothing and masks need not also
        // own an ordinary ModelBind parent. Reject an explicit bind to another actor.
        uint64_t bind = component(a.actor, 0x18);
        if (!bind) return 1;
        uint64_t table;
        if (!read_at(bind + 0x78, &table, sizeof table)) return 0;
        if (!table) return 1;
    }
    return parent_is_player(a.actor, player);
}

// Model components are published through an indirect guest initializer and retired
// through its matching release method. Track only selected live instances.
static OwnerActor world_actors[64];
static unsigned world_count;
static OwnerActor *held_candidates;
static unsigned held_count, held_capacity;
static PlayerModel active_body;
static uint32_t world_generation;
static int track_windmills, track_humanoids;
static RtDispatchHook world_init_hook, world_release_hook;

static unsigned world_kind(const char *name) {
    if (track_humanoids && (!strncmp(name, "Npc_Hylia_", 10) || !strncmp(name, "Npc_Kokiri_", 11) ||
        !strncmp(name, "Npc_Goron_", 10) || !strncmp(name, "Npc_Zora_", 9) || !strncmp(name, "Npc_Gerudo_", 11)))
        return MOTION_HUMANOID;
    if (track_windmills && (!strcmp(name, "Obj_Kakariko_Windmill_A_01") || !strcmp(name, "Obj_Kakariko_Windmill_A_02") ||
        !strcmp(name, "Obj_Kakariko_Windmill_A_03"))) return MOTION_WINDMILL;
    return 0;
}

static void forget_component_locked(uint64_t address) {
    for (unsigned i = 0; i < held_count; ++i) {
        if (held_candidates[i].link != address) continue;
        held_candidates[i] = held_candidates[--held_count];
        if (active_body.resource) O.valid = layout.valid = 0;
        break;
    }
    for (unsigned i = 0; i < world_count; ++i) {
        if (world_actors[i].link != address) continue;
        world_actors[i] = world_actors[--world_count];
        O.valid = layout.valid = 0;
        break;
    }
}

static void world_init(Cpu *c) {
    uint64_t address = c->x[0], actor = ptr(c->x[1]);
    world_init_hook.original(c);
    char name[64];
    uint32_t kind = 0, gear = 0;
    if (actor && field(address, 0x10) == actor && actor_name(actor, name)) {
        kind = world_kind(name);
        if (!kind && !world_only) gear = equipment_kind(name, EITHER_AGE);
    }
    plat_mutex_lock(&owner_lock);
    forget_component_locked(address);
    if (gear && held_count == held_capacity) {
        unsigned capacity = held_capacity ? held_capacity * 2 : 32;
        OwnerActor *entries = capacity > held_capacity ? realloc(held_candidates, capacity * sizeof *entries) : NULL;
        if (entries) held_candidates = entries, held_capacity = capacity;
    }
    if (gear && held_count < held_capacity) {
        held_candidates[held_count++] = (OwnerActor){actor, address, ++world_generation, gear};
        if (active_body.resource) O.valid = layout.valid = 0;
    }
    if (kind && world_count < sizeof world_actors / sizeof *world_actors) {
        world_actors[world_count++] = (OwnerActor){actor, address, ++world_generation, kind};
        O.valid = layout.valid = 0;
        if (rt_knob("SHIELD_TRACE", "0")) rt_log("world motion: registered %s generation %u", name, world_generation);
    }
    plat_mutex_unlock(&owner_lock);
}

static void world_release(Cpu *c) {
    plat_mutex_lock(&owner_lock);
    forget_component_locked(c->x[0]);
    plat_mutex_unlock(&owner_lock);
    world_release_hook.original(c);
}

RtDispatchHook *motion_owner_hooks(RtDispatchHook *next) {
    if (!RT_V111 || !rt_knob("DRAW_VELOCITY", "1")) return next;
    track_windmills = rt_knob("DRAW_VELOCITY_RIGID", "1");
    track_humanoids = rt_knob("DRAW_VELOCITY_NPC", "1");
    if (rt_knob("DRAW_VELOCITY_WORLD_ONLY", "0") && !track_windmills && !track_humanoids) return next;
    world_release_hook = (RtDispatchHook){.pc = MOD_MAIN_BASE + 0x3b191d0, .wrapper = world_release, .next = next};
    world_init_hook = (RtDispatchHook){.pc = MOD_MAIN_BASE + 0x3b16330, .wrapper = world_init, .next = &world_release_hook};
    return &world_init_hook;
}

static int collect_models(uint64_t player, OwnerActor actor, PlayerModel *body) {
    uint64_t model_component = component(actor.actor, 8);
    if (!model_component) return 1;
    // Only decode the implementation whose getter directly returns its model collection.
    if (field(ptr(model_component), 0xf8) != MOD_MAIN_BASE + 0x9d7160) return 1;
    uint64_t collection = field(model_component, 0x18), list = field(collection, 0x28);
    int32_t count;
    if (!collection || !read_at(collection + 0x20, &count, 4) || count < 0 || count > 16 || (count && !list)) return 0;
    for (int i = 0; i < count; ++i) {
        uint64_t model = ptr(ptr(list + (uint64_t)i * 8));
        if (!model) continue;
        // Match the model implementation used by the traced skeleton and shape binding path.
        if (field(ptr(model), 0x40) != MOD_MAIN_BASE + 0x735430) continue;
        uint64_t resource = model_resource(model);
        if (!resource) continue;
        if (actor.kind == MOTION_PLAYER) {
            char name[sizeof "Player_Adult"];
            if (!read_at(field(field(model, 0x78), 0x30), name, sizeof name)) continue;
            if (!memcmp(name, "Player_Child", sizeof name))
                *body = (PlayerModel){resource, YOUNG_LINK};
            else if (expanded_player && !memcmp(name, "Player_Adult", sizeof name))
                *body = (PlayerModel){resource, ADULT_LINK};
            else continue;
        }
        if (actor.kind >= MOTION_WINDMILL) {
            char name[64];
            if (!read_at(field(field(model, 0x78), 0x30), name, sizeof name) || !memchr(name, 0, sizeof name) ||
                world_kind(name) != actor.kind) continue;
        }
        if (O.count == OWNER_MODELS) return 0;
        O.models[O.count++] = (MotionOwner){.player = player,
                                            .actor = actor.actor,
                                            .link = actor.link,
                                            .model = model, .resource = resource,
                                            .generation = actor.generation,
                                            .kind = actor.kind};
    }
    return field(model_component, 0x18) == collection && field(collection, 0x28) == list;
}
static void refresh(uint64_t frame, int force) {
    if (!force && O.valid && O.frame == frame) return;
    MotionOwner previous[OWNER_MODELS];
    unsigned nprevious = O.count;
    memcpy(previous, O.models, nprevious * sizeof *previous);
    O.frame = frame;
    O.valid = 1;
    O.count = 0;
    uint64_t player = world_only ? 0 : player_actor();
    OwnerActor actors[OWNER_ACTORS] = {{player, 0, 0, MOTION_PLAYER}};
    uint64_t slots[OWNER_ACTORS] = {0};
    unsigned count = 1;
    MotionOwner bodies[16];
    active_body = (PlayerModel){0};
    if (((player_motion || expanded_player) && !collect_models(player, actors[0], &active_body)) || O.count > 1) {
        // A replacement can expose both bodies while a cutscene or age change is in flight.
        O.count = 0;
        active_body = (PlayerModel){0};
    }
    unsigned nbodies = player_motion ? O.count : 0;
    memcpy(bodies, O.models, nbodies * sizeof *bodies);
    O.count = 0;
    uint64_t equipment = component(player, 0x200);
    if (equipment && (!expanded_player || active_body.resource)) {
        // Eight static and thirteen dynamic slots, each a 24-byte actor link.
        for (unsigned slot = 0; slot < 21; ++slot) {
            uint64_t link = equipment + (slot < 8 ? 0x20 + slot * 24 : 0xe0 + (slot - 8) * 24);
            OwnerActor a;
            if (!actor_link(link, &a)) continue;
            char name[64];
            if (!actor_name(a.actor, name)) continue;
            a.kind = equipment_kind(name, expanded_player ? active_body.age : NO_PLAYER);
            // An occupied equipment slot plus a live bind also identifies unnamed tool variants.
            if (!a.kind && expanded_player && strncmp(name, "Armor_", 6)) a.kind = MOTION_TOOL;
            if (!a.kind) continue;
            if (!equipped_attachment(a, player)) {
                ++O.model_bind_failures;
                continue;
            }
            unsigned i;
            for (i = 0; i < count && actors[i].actor != a.actor; ++i) {
            }
            if (i != count) continue;
            slots[count] = link;
            actors[count++] = a;
        }
    }
    for (unsigned i = 1; i < count; ++i) {
        OwnerActor a = actors[i], current;
        unsigned start = O.count;
        if (!collect_models(player, a, NULL) || !actor_link(slots[i], &current) ||
            current.actor != a.actor || current.link != a.link || current.generation != a.generation ||
            !equipped_attachment(a, player)) O.count = start;
    }
    // Holder actors such as the bow's quiver can be absent from the equipment slots.
    // Their creation only supplies candidates; follow the live bind to prove ownership.
    if (expanded_player && active_body.resource) {
        for (unsigned i = 0; i < held_count; ++i) {
            OwnerActor a = held_candidates[i];
            unsigned j = 1;
            while (j < count && actors[j].actor != a.actor) ++j;
            if (a.kind == MOTION_ARMOR) {
                char name[64];
                if (!actor_name(a.actor, name) || equipment_kind(name, active_body.age) != MOTION_ARMOR) continue;
            }
            if (j != count || component(a.actor, 8) != a.link || field(a.link, 0x10) != a.actor ||
                !parent_is_player(a.actor, player)) continue;
            unsigned start = O.count;
            if (!collect_models(player, a, NULL) || O.count + nbodies > OWNER_MODELS ||
                component(a.actor, 8) != a.link || field(a.link, 0x10) != a.actor ||
                !parent_is_player(a.actor, player)) O.count = start;
        }
    }
    // Equipment has first claim on bindings when the scene is crowded.
    if (O.count + nbodies <= OWNER_MODELS) {
        memcpy(O.models + O.count, bodies, nbodies * sizeof *bodies);
        O.count += nbodies;
    }
    for (unsigned i = 0; i < O.count; ++i) O.models[i].player_form = active_body.resource;
    if (player && (player_actor() != player || component(player, 0x200) != equipment)) O.count = 0;
    for (unsigned i = 0; i < world_count; ++i) {
        OwnerActor a = world_actors[i];
        if (field(a.link, 0x10) != a.actor || component(a.actor, 8) != a.link) continue;
        unsigned start = O.count;
        if (!collect_models(0, a, NULL) || field(a.link, 0x10) != a.actor || component(a.actor, 8) != a.link) O.count = start;
    }
    for (unsigned i = 0; i < O.count; ++i) {
        MotionOwner *m = &O.models[i];
        for (unsigned j = 0; j < nprevious; ++j) {
            const MotionOwner *p = &previous[j];
            if (m->player == p->player && m->actor == p->actor && m->link == p->link &&
                m->generation == p->generation && m->model == p->model && m->resource == p->resource &&
                m->player_form == p->player_form && m->kind == p->kind) {
                m->lifetime = p->lifetime;
                break;
            }
        }
        if (!m->lifetime) {
            m->lifetime = ++O.serial;
            if (rt_knob("SHIELD_TRACE", "0")) {
                char name[64], asset[64];
                if (actor_name(m->actor, name) && read_at(field(field(m->model, 0x78), 0x30), asset, sizeof asset))
                    rt_log("equipped motion: %s model lifetime %llu asset %.*s class %u adult %d", name,
                           (unsigned long long)m->lifetime, (int)sizeof asset, asset, m->kind, m->player && active_body.age == ADULT_LINK);
            }
        }
    }
}
static int binding_address_order(const void *a, const void *b) {
    uint64_t x = ((const MotionOwnerBinding *)a)->address, y = ((const MotionOwnerBinding *)b)->address;
    return x < y ? -1 : x > y;
}

static void capture_model_buffers(MotionOwnerSnapshot *out) {
    unsigned equipment_bindings = 0;
    for (unsigned i = 0; i < O.count; ++i) {
        MotionOwner owner = O.models[i];
        unsigned before_model = out->count;
        uint32_t count = 0;
        if (!read_at(owner.model + 0x20, &count, 4) || count > 128) continue;
        uint64_t shapes = field(owner.model, 0x100);
        uint64_t shape_blocks[128];
        if (!shapes || shapes > UINT64_MAX - (0x20 + (uint64_t)count * 0x70)) continue;
        int complete = read_pointer_column(shapes + 0x20, count, 0x70, shape_blocks);
        for (unsigned shape = 0; shape < count; ++shape) {
            uint64_t blocks = complete ? shape_blocks[shape] : field(shapes + (uint64_t)shape * 0x70, 0x20);
            uint64_t buffers[2];
            if (!blocks || blocks > UINT64_MAX - 0x58) continue;
            if (!read_pointer_column(blocks + 8, 2, 0x48, buffers)) {
                buffers[0] = field(blocks, 8);
                buffers[1] = field(blocks, 0x50);
            }
            for (unsigned slot = 0; slot < 2; ++slot) {
                uint64_t buffer = buffers[slot];
                buf_t b;
                pool_t pool;
                if (!read_at(buffer, &b, sizeof b) || b.magic != MAGIC('B', 'U', 'F', 0) ||
                    !read_at((uint64_t)(uintptr_t)b.pool, &pool, sizeof pool) || pool.magic != NVN_POOL_MAGIC ||
                    b.off < 0 || b.size < 256 || b.size > 65536 || !pool.mem || (uint64_t)b.off > pool.size ||
                    b.size > pool.size - (uint64_t)b.off)
                    continue;
                uint64_t base = (uint64_t)(uintptr_t)pool.mem;
                if (base > UINT64_MAX - (uint64_t)b.off || base + (uint64_t)b.off > UINT64_MAX - b.size) continue;
                uint64_t address = base + (uint64_t)b.off;
                if (out->count == MOTION_OWNER_BINDINGS) {
                    ++O.capacity_misses;
                    out->count = owner.kind >= MOTION_WINDMILL ? before_model : owner.kind == MOTION_PLAYER ? equipment_bindings : 0;
                    return;
                }
                owner.part = (uint64_t)shape + 1;
                out->bindings[out->count++] = (MotionOwnerBinding){
                    .address = address, .size = b.size, .buffer = buffer, .owner = owner};
            }
        }
        if (owner.kind < MOTION_PLAYER) equipment_bindings = out->count;
    }
}

void motion_owner_release(MotionOwnerSnapshot *snapshot) {
    if (snapshot && __atomic_sub_fetch(&snapshot->refs, 1, __ATOMIC_ACQ_REL) == 0) free(snapshot);
}

void motion_owner_shutdown(void) {
    plat_mutex_lock(&owner_lock);
    motion_owner_release(O.published);
    O.published = NULL;
    O.valid = layout.valid = 0;
    free(held_candidates);
    held_candidates = NULL;
    O.count = O.cached.count = world_count = held_count = held_capacity = 0;
    active_body = (PlayerModel){0};
    plat_mutex_unlock(&owner_lock);
}

// Submissions retain the same immutable identity list until the producer discovers
// another generation. A queued replay can finish using its original list after a swap.
MotionOwnerSnapshot *motion_owner_acquire(void) {
    if (!motion_owner_enabled()) return NULL;
    plat_mutex_lock(&owner_lock);
    int refreshed = !O.valid, audit = 0;
    uint64_t started = owner_trace && refreshed ? plat_now_ns() : 0;
    if (!O.valid && layout_on && layout_matches()) {
        ++layout.hits;
        audit = layout_check && O.published && O.producer_frame % 30 == 0;
        if (!audit) {
            O.frame = O.producer_frame;
            O.valid = 1;
        }
    }
    if (!O.valid) {
        if (layout_on) {
            layout.count = layout.used = 0;
            layout.mapping = mem_map_gen();
            layout.valid = recording_layout = 1;
            ++layout.rebuilds;
        }
        refresh(O.producer_frame, 1);
        O.cached.count = 0;
        capture_model_buffers(&O.cached);
        if (layout_on) seal_layout();
        qsort(O.cached.bindings, O.cached.count, sizeof *O.cached.bindings, binding_address_order);
        unsigned kept = 0;
        for (unsigned i = 0; i < O.cached.count;) {
            const MotionOwnerBinding *binding = &O.cached.bindings[i];
            uint64_t end = binding->address + binding->size;
            unsigned next = i + 1;
            while (next < O.cached.count && O.cached.bindings[next].address < end) {
                const MotionOwnerBinding *overlap = &O.cached.bindings[next++];
                if (end < overlap->address + overlap->size) end = overlap->address + overlap->size;
            }
            if (next == i + 1) O.cached.bindings[kept++] = *binding;
            i = next;
        }
        O.cached.count = kept;
        if (O.published && (O.published->count != kept ||
            memcmp(O.published->bindings, O.cached.bindings, kept * sizeof *O.cached.bindings))) {
            if (audit) rt_fatal("motion owner: cached bindings disagree with a fresh model walk");
            motion_owner_release(O.published);
            O.published = NULL;
        }
    }
    if (started) layout.time_ns += plat_now_ns() - started;
    if (owner_trace && refreshed && O.producer_frame % 30 == 0)
        rt_log("shield owner: frame %llu models %u bindings %u layout hits %llu rebuilds %llu cumulative cost %.2f ms",
               (unsigned long long)O.producer_frame, O.count, O.cached.count,
               (unsigned long long)layout.hits, (unsigned long long)layout.rebuilds, layout.time_ns / 1e6);
    if (!O.published && O.cached.count) {
        O.published = malloc(sizeof *O.published);
        if (O.published) {
            O.published->count = O.cached.count;
            O.published->refs = 1;
            memcpy(O.published->bindings, O.cached.bindings, O.cached.count * sizeof *O.cached.bindings);
        }
    }
    MotionOwnerSnapshot *snapshot = O.published;
    if (snapshot) __atomic_add_fetch(&snapshot->refs, 1, __ATOMIC_RELAXED);
    plat_mutex_unlock(&owner_lock);
    return snapshot;
}

void motion_owner_present(void) {
    if (!motion_owner_enabled()) return;
    plat_mutex_lock(&owner_lock);
    ++O.producer_frame;
    O.valid = 0;
    plat_mutex_unlock(&owner_lock);
}

static void forget(uint64_t buffer, uint64_t address, uint64_t size) {
    if (!motion_owner_enabled()) return;
    plat_mutex_lock(&owner_lock);
    for (unsigned i = 0; i < O.cached.count; ++i) {
        MotionOwnerBinding *b = &O.cached.bindings[i];
        if (b->buffer != buffer && !(size && b->address < address + size && address < b->address + b->size)) continue;
        O.cached.count = O.count = 0;
        O.valid = layout.valid = 0;
        break;
    }
    plat_mutex_unlock(&owner_lock);
}
void motion_owner_forget(uint64_t buffer) { forget(buffer, 0, 0); }
void motion_owner_forget_range(uint64_t address, uint64_t size) {
    if (address <= UINT64_MAX - size) forget(0, address, size);
}
