enum { MESH_ARGUMENTS_PER_PAGE = 4096, MESH_ARGUMENT_BYTES = 12, MESH_PREFETCH_LIMIT = 64 };
#define MESH_ARGUMENT_PAGE_BYTES (MESH_ARGUMENTS_PER_PAGE * MESH_ARGUMENT_BYTES)

typedef struct {
    ScratchUse *page;
    VkDeviceSize offset;
} MeshArgument;

typedef struct {
    const p_draw_mesh_ind *packet;
    MeshArgument argument;
    uint64_t allocation, incarnation, mapping, origin_generation;
    VkDeviceSize source_offset;
} MeshAheadArgument;

typedef struct {
    MeshAheadArgument slots[MESH_PREFETCH_LIMIT];
    RcSourceRange ranges[MESH_PREFETCH_LIMIT];
    RcRegistryPosition inspected;
    uint64_t valid, topology, recorder;
    uint32_t next, count, replay_break;
} MeshAheadPlan;

typedef struct {
    VkRegularDeviceRead input;
    VkMemSpan selected;
    MeshArgument argument;
    uint64_t copied_part;
    uint8_t ahead;
} MeshArgumentRead;
