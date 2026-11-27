typedef struct {
    VkImage image;
    VkImageView view;
    VkTextureTableViewHold *hold;
} TextureTableView;

typedef struct {
    uint32_t id;
    uint64_t registration;
    RcSourceRange authored, resolved;
    RcRegistryPosition refresh_by;
    TextureTableView views[VK_POOL_KINDS];
    uint8_t resolved_view, retry, cold;
    uint32_t history_standins, history_format;
} TextureTableCell;

typedef struct {
    RcSourceRange authored, resolved;
    RcRegistryPosition refresh_by;
    uint64_t registration;
    uint32_t id, first_view, view_count;
    uint8_t retry;
} NamedTableBaseCell;

typedef struct {
    TextureTableView selected;
    uint32_t kind;
} NamedTableBaseView;

struct NamedTableBase {
    NamedTableBaseCell *cells;
    NamedTableBaseView *views;
    uint16_t *by_cell;
    uint64_t epoch, capture_ns;
    uint32_t refs, ncells, nviews;
    uint8_t trace_prefix, measure_prefix;
};

