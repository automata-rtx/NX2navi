// Explicit preparation boundary for CPU-provided sampled textures. All calls require the texture lock.
#pragma once
#include "vk.h"
#include "resource_core_registry.h"

typedef struct VkTextureRegistrationScope VkTextureRegistrationScope;
VkTextureRegistrationScope *vk_texture_registration_scope_begin(void);
VkTextureRegistrationScope *vk_texture_registration_scope_retain(VkTextureRegistrationScope *);
int vk_texture_registration_scope_current(const VkTextureRegistrationScope *);
uint64_t vk_texture_registration_scope_publication(const VkTextureRegistrationScope *);
void vk_texture_registration_scope_end(VkTextureRegistrationScope *);
// An actual recorder can resolve cold descriptors until its CPU part or joined continuation stops.
VkTextureRegistrationScope *vk_texture_registration_record_begin(VkTextureRegistrationScope *carried, int resumed);
void vk_texture_registration_record_end(VkTextureRegistrationScope *, int resumed);
uint64_t vk_texture_registration_record_revision(void);
void vk_backend_registration_record_progress(void);
int vk_texture_release_ordered(const tex_t *, uint64_t queued_publication);
// Selected by the command recorder. A scope preserves metadata; exact previously selected image instances
// have their own recording/publication holds. A null scope selects the current registration.
VkTextureRegistrationScope *vk_exec_texture_registration_scope(void);
VkTextureRegistrationScope *vk_exec_texture_registration_select(VkTextureRegistrationScope *);
uint64_t vk_exec_texture_pool(void);
int vk_texture_pool_slot_locked(uint64_t pool, int logical); // maps a guest descriptor slot to its native adapter slot
int vk_texture_pool_count_locked(uint64_t pool);
int vk_texture_pool_primary(uint64_t pool);
int vk_texture_pool_logical_locked(uint64_t pool, int native_slot);
uint64_t vk_texture_pool_slot_token(uint64_t pool, int logical);
uint64_t vk_texture_registration_scope_token(void); // zero when the selected horizon still matches current publications
uint64_t vk_texture_registration_publication(void); // immutable descriptor publication selected by this scope
int vk_texture_registration_changes_locked(uint64_t pool, uint64_t from, uint64_t to, void (*visit)(int, void *), void *arg);
enum { VK_TEXTURE_REGISTRATION_CURRENT = 0, VK_TEXTURE_REGISTRATION_EXACT = 1,
       VK_TEXTURE_REGISTRATION_ABSENT = -1, VK_TEXTURE_REGISTRATION_GONE = -2 };
int vk_texture_registration_image_locked(int id, const VkTexImage **, view_t *, int *has_view, uint64_t *source_size);
int vk_texture_registration_expected_locked(int id, VkImage *expected); // metadata only, no native use
int vk_texture_registration_view_format_locked(int logical, uint32_t *format);
void vk_texture_registration_report_unavailable(int logical);
const VkTexImage *vk_texture_current_registration_locked(int logical, view_t *, int *has_view);
void vk_texture_registration_note_locked(int native_slot, const VkTexImage *image, const view_t *view, int has_view);

typedef enum {
    VK_TEXTURE_SAMPLE_READY,
    VK_TEXTURE_SAMPLE_PREPARE,
    VK_TEXTURE_SAMPLE_FALLBACK,
    VK_TEXTURE_SAMPLE_DEFERRED,
    VK_TEXTURE_SAMPLE_UNAVAILABLE,
    VK_TEXTURE_SAMPLE_ABSENT,
    VK_TEXTURE_SAMPLE_GONE,
    VK_TEXTURE_SAMPLE_CANONICAL_REFUSED,
    // Current descriptor with a verified hole in its qualified storage mapping.
    VK_TEXTURE_SAMPLE_UNBACKED
} VkTextureSampleStatus;

typedef struct {
    const char *stage;
    RcRegistryPosition position;
    RcRegistryResult result;
    VkImage image;
    uint64_t registration, material, address, bytes, upload_retry;
    uint64_t material_version, material_payload, source_copy_version;
    uint8_t recorded, uploaded, tracking_failure, material_provider;
} VkTextureSampleRefusal;

typedef struct {
    uint64_t registration;
    int native_slot;
    uint8_t canonical, refused, unbacked, projected;
} VkTextureReadKey;

// A caller with an exact sampled selection can prepare the derived view without rediscovering its source.
const VkTexImage *vk_texture_flat3d_selected_locked(const VkTexImage *, VkTextureReadKey, uint32_t layer,
                                                    VkCommandBuffer, int required);
int vk_texture_flat3d_selected_current_locked(VkTextureReadKey, VkImage child);
const VkTexImage *vk_texture_current_registration_read_locked(int logical, view_t *, int *, VkTextureReadKey *);

typedef struct VkTextureHistorical3D VkTextureHistorical3D;
typedef struct RcVmaDependency RcVmaDependency;
typedef struct TextureImagePublication TextureImagePublication;
VkTextureSampleStatus vk_texture_history_flat3d_locked(int logical, const VkTexImage **image, VkTextureHistorical3D **plan);
int vk_texture_history_flat3d_installed_locked(int logical, const TextureImagePublication *set_images,
                                              uint32_t descriptor, VkImage expected);
int vk_texture_history_flat3d_current(void *plan);
VkResult vk_texture_history_flat3d_prepare(void *plan, RcVmaDependency *dependency);
int vk_texture_history_flat3d_record_locked(VkTextureHistorical3D *plan, VkCommandBuffer cb);
void vk_texture_history_flat3d_cancel(VkTextureHistorical3D *plan);

typedef struct {
    const VkTexImage *image;
    view_t view;
    int has_view, native_slot, historical;
    uint64_t registration;
    int canonical;
    // Current independently placed GPU material with complete ordered native coverage.
    int projected;
} VkTextureSample;

// Temporary direct-sample failure observer. The caller holds the texture lock.
void vk_texture_sample_failure_identity_locked(int logical, int native, int history,
    const VkTextureSample *, RcRegistryPosition read);

// A historical READY sample carries its finalized registration and an immutable provider. No current native slot.
int vk_texture_history_sample_current_locked(int logical, uint64_t registration, VkImage image);
VkTexturePresentSource *vk_texture_history_sample_retain_locked(int logical, uint64_t registration, VkImage image);

// Attribute activity to the physical member already selected under the texture lock. No slot refill.
int vk_texture_pool_note_selected_locked(const VkTextureSample *, uint32_t *entry, VkTextureReadKey *key);

typedef struct VkTextureAliasRead VkTextureAliasRead;
enum { VK_TEXTURE_ALIAS_SAMPLE_FORCE = 1, VK_TEXTURE_ALIAS_SAMPLE_LINEAR_RGBA8_VIEW = 2 };
int vk_texture_alias_sample_capture_locked(int logical, VkTextureAliasRead **, VkTextureSample *, VkTexImage *shape,
                                           unsigned options, VkTextureAliasFailure *);
// Only used with the original prepared sample / pool publication and the texture lock held.
const RcInterval *vk_texture_selected_sample_intervals_locked(VkTextureReadKey, VkImage, uint32_t *count);
// Terminal inspection under the original ordered input. Shares selection and coverage checks with capture;
// no native storage, registrations, physical references, or command effects are acquired.
int vk_texture_alias_sample_inspect_locked(int logical, RcRegistryPosition read, int force, VkTextureAliasFailure *);
void vk_texture_alias_sample_report_layout_locked(int logical, const VkTextureAliasFailure *);
int vk_texture_alias_sample_current_locked(int logical, VkTextureAliasRead *);
int vk_texture_alias_published_inspect_locked(int logical, const VkTextureAliasRead *, RcRegistryPosition read);
int vk_texture_alias_published_current_locked(int logical, VkTextureAliasRead *, RcRegistryPosition read);
typedef void (*VkAliasPoolMember)(int logical, const VkTextureSample *, void *);
void vk_texture_alias_pool_members_locked(uint64_t pool, VkAliasPoolMember, void *);
VkTextureAliasRead *vk_texture_publication_alias_locked(const TextureImagePublication *, uint32_t descriptor, VkImage);
int vk_texture_publication_retain_alias_locked(TextureImagePublication *, uint32_t descriptor, VkImage, VkTextureAliasRead *);

// Query never allocates, uploads, revives an entry or changes its lifetime. A ready result remains valid only
// while the caller holds the texture lock; recording use is explicit and must precede releasing that lock.
VkTextureSampleStatus vk_texture_sample_query_locked(int id, VkTextureSample *out);
// Preparation may allocate/upload/revive. Cold eligible slots enter this path; unrelated resource classes use
// FALLBACK. Deferred work preserves the replay's existing ordered retry signal and is never published as ready.
VkTextureSampleStatus vk_texture_sample_prepare_locked(int id, VkTextureSample *out);
void vk_texture_sample_use_locked(const VkTextureSample *sample);
// One registration selection for direct and bindless consumers. FORCE_COMPAT is an explicit provider class for
// native substitutions and storage views. A deferred ordinary selection leaves the recording unpublished.
enum { VK_TEXTURE_READ_REQUIRED = 1, VK_TEXTURE_READ_FORCE_COMPAT = 2, VK_TEXTURE_READ_LINEAR_RGBA8_VIEW = 4 };
VkTextureSampleStatus vk_texture_resolve_sample_locked(int logical, unsigned flags, VkTextureSample *out);
// On a definitive refusal, export facts from the same selector. No second provider lookup.
VkTextureSampleStatus vk_texture_resolve_sample_report_locked(int logical, unsigned flags, VkTextureSample *out,
                                                              VkTextureSampleRefusal *refused);
// Peek through the selected registration scope and query its exact current provider under the same lock.
// Historical material still enters ordered acquisition. No provider may be created or adopted here.
VkTextureSampleStatus vk_texture_select_sample_locked(int logical, unsigned flags, VkTextureSample *out);
struct VkExec;
// Record a dependency only for a required current sample whose observation hit an earlier positioned GPA writer.
int vk_texture_sample_wait_gpa_locked(struct VkExec *ex, int logical);
// A current registered ordinary material can borrow the same exact staged reconstruction as texture-to-buffer.
// Capture and install hold the texture lock. The recorder waits outside it at the original input position.
VkTextureRestore *vk_texture_sample_restore_capture_locked(int logical);
typedef struct {
    VkTexImage image;
    view_t view;
    int has_view;
} VkTextureRestoreShape;
// Inspect an exact ordinary nonresident recipe and its view. A requested receipt retains this same proof.
int vk_texture_sample_restore_plan_locked(int logical, VkTextureRestoreShape *, VkTextureRestore **);
int vk_texture_sample_restore_current(void *);
VkTextureSampleStatus vk_texture_sample_restore_install_locked(VkTextureRestore *, VkTextureSample *);
// Validate a retained descriptor at the current logical read position. This is a source/instance check, not a
// lifetime acquisition; the descriptor owner must already retain the expected image through its submitted use.
// Source-dependent compatibility resources retain the caller's registration, epoch and authority guards.
int vk_texture_binding_current_locked(int id, VkImage expected);
// A successful receipt permits unchanged outer guards to reuse before the returned read-phase boundary of the
// next writer or sealed declaration prefix. A zero next_write.scene means no current-source boundary. Retain the originating read position and mapping/protection
// serials when aggregating; the writer's own read phase must recheck its writable aliases.
// Positive results distinguish an exact physical binding from one whose readiness depends on guest-source
// authority. Both retain registration/lifetime guards; SOURCE needs ordered registry-write invalidation. LEGACY
// additionally requires the legacy authority epoch even within its single-operation interval.
enum { VK_TEXTURE_BINDING_DIRECT = 1, VK_TEXTURE_BINDING_SOURCE = 2, VK_TEXTURE_BINDING_LEGACY = 4 };
int vk_texture_binding_receipt_locked(int id, VkImage expected, RcRegistryPosition *next_write);
// Refresh the selected ordinary source's proof using the exact registration already chosen for the descriptor.
// The caller owns the selected native image and holds the texture lock.
int vk_texture_resolved_receipt_locked(VkTextureReadKey key, VkImage expected, RcRegistryPosition *next_write);
int vk_texture_sample_unbacked_current_locked(VkTextureReadKey);
// Bindless aggregate only: requires source/schedule notifications, topology epoch races, an open-position gate,
// and native descriptor ownership. The returned actual producer edge does not authorize a source capture.
int vk_texture_binding_schedule_locked(int id, VkImage expected, RcRegistryPosition *next_read);
int vk_texture_resolved_schedule_locked(VkTextureReadKey key, VkImage expected, RcRegistryPosition *next_read);
int vk_texture_projected_sample_receipt_locked(VkTextureReadKey, VkImage, VkTextureSample *);
// The caller protects the selected native set and its indexed descriptor. Only the exact ordinary material
// held by that descriptor can renew its scoped source permission after logical residency is detached.
int vk_texture_published_sample_schedule_locked(const TextureImagePublication *set_images, uint32_t descriptor,
                                               VkTextureReadKey key, VkImage expected, RcRegistryPosition *next_read);
int vk_texture_published_alias_schedule_locked(const TextureImagePublication *, uint32_t descriptor, int logical,
    VkTextureReadKey receiver, VkImage expected, const VkTexImage **source, view_t *, int *has_view,
    RcRegistryPosition *next_read);
// Live GPU-native producer. Its actual writer must precede the read, and its published pool view must still match.
int vk_texture_pool_current_view_locked(const TextureImagePublication *set, uint32_t descriptor,
    int logical, VkImage expected, VkTexImage *image, view_t *view, int *has_view);
int vk_texture_pool_gpu_sample_locked(int logical, VkImage expected, VkTextureSample *);
int vk_texture_pool_gpu_hold_locked(TextureImagePublication *, uint32_t descriptor, const VkTextureSample *);
int vk_texture_pool_gpu_layout_current(const TextureImagePublication *, const VkImage *feedback, uint32_t count);
// Indexed physical ownership only. The caller must still prove the selected source at its read position.
int vk_texture_publication_contains_image_locked(const TextureImagePublication *, uint32_t descriptor, VkImage expected);
int vk_texture_publication_contains_native_locked(const TextureImagePublication *, uint32_t descriptor, VkImage expected);
// Copy a ring cell's exact native lease from its still-owned publication. 0 means no matching native cell, -1 means its lease could not be transferred.
int vk_texture_publication_copy_native_locked(TextureImagePublication *destination, const TextureImagePublication *source,
                                               uint32_t descriptor, VkImage expected);
