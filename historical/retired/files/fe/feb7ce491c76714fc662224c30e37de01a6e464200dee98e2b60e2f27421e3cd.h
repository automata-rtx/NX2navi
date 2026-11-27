#ifndef REPLAY_ROUTE_TRACE_H
#define REPLAY_ROUTE_TRACE_H

#include <stdint.h>

#define ROUTE_STAGES(X) \
    X(BODY, "body") X(DECLARE, "declare") X(RETIRE, "retire") \
    X(TARGET, "target") X(SHADER, "shader") X(PIPELINE, "pipeline") \
    X(STATE, "state") X(BIND, "bind") X(RESOURCE, "resource") X(DESC, "descriptor") \
    X(NAMED_CAPTURE, "named_capture") X(NAMED_PLAN, "named_plan") X(NAMED_INSTALL, "named_install") \
    X(PREFIX_VALIDATE, "prefix_validate") X(PREFIX_APPLY, "prefix_apply") \
    X(PREFIX_REF, "prefix_ref") X(MATERIAL_RESOLVE, "material_resolve") \
    X(TYPED_VIEW_LOOKUP, "typed_view_lookup") X(SELECTED_VIEW_HOLD, "selected_view_hold") \
    X(POOL, "pool") X(ISSUE, "issue") X(LOCK, "lock") X(WAIT, "wait") X(SUBMIT, "submit") X(SYNC, "sync")

#define ROUTE_ENUM(stage, label) ROUTE_##stage,
enum { ROUTE_STAGES(ROUTE_ENUM) ROUTE_STAGE_COUNT };
#undef ROUTE_ENUM

typedef struct ReplayRouteScope {
    struct ReplayRouteScope *outer;
    uint64_t begin, children;
    unsigned stage;
} ReplayRouteScope;

extern _Thread_local ReplayRouteScope *replay_route_scope;
void replay_route_stage_begin(ReplayRouteScope *scope, unsigned stage);
void replay_route_stage_finish(ReplayRouteScope *scope);
void vk_exec_table_reuse_census_report(int start);
static inline void replay_route_stage_end(ReplayRouteScope *scope) {
    if (scope->begin) replay_route_stage_finish(scope);
}

#define ROUTE_STAGE(name, stage) \
    ReplayRouteScope name __attribute__((cleanup(replay_route_stage_end))) = {0}; \
    if (replay_route_scope) replay_route_stage_begin(&(name), stage)
#define ROUTE_END(name) replay_route_stage_end(&(name))
#define ROUTE_CALL(stage, expression) ({ ROUTE_STAGE(_route_call, stage); (expression); })

#endif
