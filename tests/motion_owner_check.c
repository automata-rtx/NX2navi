// Exercise the producer's actual model walk with synthetic guest memory.
#include <assert.h>
#include "../runtime/motion_owner.c"

const int rt_game_version = 111;
static unsigned char guest[256 * 1024];
static size_t used;
uint64_t fixture_main_base;
int mem_read_hold(uint64_t a, uint64_t n) {
    uint64_t begin = (uintptr_t)guest;
    return a >= begin && a - begin <= used && n <= used - (a - begin);
}
void mem_read_release(void) {}
void mem_kernel_access(uint64_t a, uint64_t n) { (void)a; (void)n; }
uint32_t mem_map_gen(void) { return 1; }
void plat_mutex_lock(PlatMutex *m) { (void)m; }
void plat_mutex_unlock(PlatMutex *m) { (void)m; }
void plat_once(PlatOnce *o, void (*f)(void *), void *arg) { (void)o; f(arg); }
uint64_t plat_now_ns(void) { return 0; }
void rt_log(const char *fmt, ...) { (void)fmt; }
void rt_fatal(const char *fmt, ...) { fprintf(stderr, "%s\n", fmt); abort(); }
int rt_knob(const char *key, const char *d) { (void)key; return atoi(d); }

static uint64_t alloc_guest(size_t n) {
    uint64_t a = (uintptr_t)(guest + used);
    used += (n + 7) & ~(size_t)7;
    assert(used <= sizeof guest);
    return a;
}
static uint64_t name_string(const char *name) {
    uint64_t a = alloc_guest(64);
    assert(strlen(name) < 64);
    strcpy((char *)(uintptr_t)a, name);
    return a;
}
static void write64(uint64_t a, uint64_t value) { memcpy((void *)(uintptr_t)a, &value, 8); }
static void write32(uint64_t a, uint32_t value) { memcpy((void *)(uintptr_t)a, &value, 4); }
typedef struct { uint64_t actor, components, model_component, model, model_info, handle; } FixtureActor;

static FixtureActor make_actor(const char *name, const char *model_name) {
    FixtureActor a = {alloc_guest(0x300), alloc_guest(0x400), alloc_guest(0x60),
                      alloc_guest(0x120), alloc_guest(0x40), alloc_guest(0x50)};
    uint64_t model_table = alloc_guest(0x110), instance_table = alloc_guest(0x50);
    uint64_t collection = alloc_guest(0x30), list = alloc_guest(8), slot = alloc_guest(8);
    write64(a.actor + 0x20, name_string(name));
    write64(a.actor + 0x270, a.components);
    write64(a.components + 8, a.model_component);
    write64(a.handle + 0x40, a.actor);
    write32(a.handle + 0x48, 1);
    write64(a.model_component, model_table);
    write64(a.model_component + 0x10, a.actor);
    write64(a.model_component + 0x18, collection);
    write64(model_table + 0xf8, MOD_MAIN_BASE + 0x9d7160);
    write32(collection + 0x20, 1);
    write64(collection + 0x28, list);
    write64(list, slot); write64(slot, a.model);
    write64(a.model, instance_table);
    write64(instance_table + 0x40, MOD_MAIN_BASE + 0x735430);
    write64(a.model + 0xd8, name_string("FMDL"));
    write64(a.model + 0x78, a.model_info);
    write64(a.model_info + 0x30, name_string(model_name));
    return a;
}
static void link_to(uint64_t slot, FixtureActor a) {
    write64(slot + 8, a.handle);
    write32(slot + 16, 1);
}
static uint64_t lifetime(FixtureActor a) {
    for (unsigned i = 0; i < O.count; ++i)
        if (O.models[i].actor == a.actor) return O.models[i].lifetime;
    return 0;
}

static void noop(Cpu *c) { (void)c; }

static void publish(FixtureActor a) {
    uint64_t argument = alloc_guest(8);
    write64(argument, a.actor);
    Cpu c = {0};
    c.x[0] = a.model_component;
    c.x[1] = argument;
    world_init_hook.original = noop;
    world_init(&c);
}

static uint64_t attach(FixtureActor child, FixtureActor parent) {
    uint64_t bind = alloc_guest(0xa0);
    write64(child.components + 0x18, bind);
    link_to(bind + 0x70, parent);
    return bind;
}

int main(void) {
    uint64_t singleton = alloc_guest(8), manager = alloc_guest(0x488);
    fixture_main_base = singleton - 0x4e371d0;
    assert(motion_owner_enabled() && expanded_player && layout_on);
    assert(motion_owner_hooks(NULL) == &world_init_hook);
    assert(world_kind("Obj_Kakariko_Windmill_A_01") == MOTION_WINDMILL);
    assert(world_kind("Npc_Hylia_Test") == MOTION_HUMANOID);
    assert(world_kind("Dm_Npc_Hylia_Test") == 0);
    write64(singleton, manager);
    FixtureActor player = make_actor("Player", "Player_Adult");
    FixtureActor sword = make_actor("Weapon_Sword_Master", "Weapon_Sword_Master");
    FixtureActor other = make_actor("Weapon_Sword_Master", "Weapon_Sword_Master");
    write64(manager + 0x480, player.actor);
    uint64_t equipment = alloc_guest(0x240), bind = alloc_guest(0xa0);
    write64(player.components + 0x200, equipment);
    write64(sword.components + 0x18, bind);
    link_to(bind + 0x70, player);
    link_to(equipment + 0x20, sword);
    player_motion = expanded_player = 1;
    refresh(1, 1);
    uint64_t initial = lifetime(sword);
    assert(active_body.age == ADULT_LINK && lifetime(player) && initial && !lifetime(other));
    refresh(2, 1);
    assert(lifetime(sword) == initial);
    link_to(bind + 0x70, other);
    refresh(3, 1);
    assert(!lifetime(sword));
    link_to(bind + 0x70, player);
    refresh(4, 1);
    assert(lifetime(sword) && lifetime(sword) != initial);
    initial = lifetime(sword);
    write64(sword.model + 0xd8, name_string("FMDL"));
    refresh(5, 1);
    assert(lifetime(sword) && lifetime(sword) != initial);
    write32(sword.handle + 0x48, 2);
    refresh(6, 1);
    assert(!lifetime(sword));
    write32(sword.handle + 0x48, 1);
    write64(player.model_info + 0x30, name_string("Player_Child"));
    refresh(7, 1);
    assert(active_body.age == YOUNG_LINK && lifetime(player) && lifetime(sword));
    write64(player.model_info + 0x30, name_string("Player_Adult_Dark"));
    refresh(8, 1);
    assert(active_body.age == NO_PLAYER && !lifetime(player) && !lifetime(sword));

    FixtureActor mask = make_actor("Armor_Child_Mask_Keaton", "mask");
    FixtureActor tunic = make_actor("Armor_Adult_Goron", "tunic");
    FixtureActor boots = make_actor("Armor_Adult_HeavyBoot", "boots");
    link_to(equipment + 0x38, mask);
    link_to(equipment + 0x50, tunic);
    link_to(equipment + 0x68, boots);
    FixtureActor sling = make_actor("Weapon_Range_SlingShot", "slingshot");
    FixtureActor stick = make_actor("Weapon_DekuStick", "stick");
    FixtureActor potion = make_actor("Weapon_Bottle_RedPotion", "bottle");
    FixtureActor shop = make_actor("Weapon_Bottle_RedPotion", "bottle");
    publish(sling); publish(stick); publish(potion); publish(shop);
    attach(sling, player); attach(stick, player); attach(potion, player);
    write64(player.model_info + 0x30, name_string("Player_Child"));
    refresh(9, 1);
    assert(lifetime(mask) && !lifetime(tunic) && !lifetime(boots));
    assert(lifetime(sling) && lifetime(stick) && lifetime(potion) && !lifetime(shop));
    uint64_t mask_bind = attach(mask, other);
    refresh(10, 1);
    assert(!lifetime(mask));
    write64(mask_bind + 0x78, 0);
    write32(mask.handle + 0x48, 2);
    refresh(11, 1);
    assert(!lifetime(mask));

    write64(player.model_info + 0x30, name_string("Player_Adult"));
    FixtureActor bow = make_actor("Weapon_Range_Bow", "bow");
    FixtureActor arrow = make_actor("NormalArrow", "arrow");
    publish(bow); publish(arrow);
    attach(bow, player);
    uint64_t arrow_bind = attach(arrow, bow);
    refresh(12, 1);
    uint64_t nocked = lifetime(arrow);
    assert(lifetime(bow) && nocked && lifetime(tunic) && lifetime(boots) && !lifetime(mask));
    write64(arrow_bind + 0x78, 0);
    refresh(13, 1);
    assert(!lifetime(arrow) && lifetime(bow));
    link_to(arrow_bind + 0x70, bow);
    refresh(14, 1);
    assert(lifetime(arrow) && lifetime(arrow) != nocked);
    Cpu release = {0};
    release.x[0] = arrow.model_component;
    world_release_hook.original = noop;
    world_release(&release);
    refresh(15, 1);
    assert(!lifetime(arrow) && lifetime(bow));

    puts("Passed both player bodies, worn masks, tunic and boots, held tools, nested arrow, release,");
    puts("foreign and stale owners, identical props, age changes and model replacement.");
    return 0;
}
