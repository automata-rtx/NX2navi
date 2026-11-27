#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "resource_core_budget.h"

static RcAdmission admission;
static void *owned;
static unsigned releases;

_Noreturn static void rt_fatal(const char *reason) {
    fprintf(stderr, "%s\n", reason);
    exit(1);
}

RcAdmissionStatus resource_core_budget_retire(RcBudgetTicket *ticket) {
    return rc_admission_retire(&admission, ticket->token, ticket->producer, &ticket->token);
}

RcAdmissionStatus resource_core_budget_destroyed(RcBudgetTicket *ticket) {
    assert(!owned);
    RcAdmissionStatus status = rc_admission_destroyed(&admission, ticket->token, ticket->producer);
    if (status == RC_ADMISSION_OK) *ticket = (RcBudgetTicket){0};
    return status;
}

static void free_payload(void *bytes) {
    assert(bytes == owned && admission.retained.amount[0] == 0 && admission.pending.amount[0] == 960);
    free(bytes);
    owned = NULL;
    releases++;
}

#define free free_payload
#include "production_payload.inc"
#undef free

int main(void) {
    RcAdmissionDomain domain = {.kind = RC_ADMISSION_RAM, .limit = 960};
    RcAdmissionRecord records[2];
    RcAdmissionVector footprint = {{960}};
    RcBudgetTicket charge = {.producer = RC_BUDGET_SNAPSHOT};
    assert(rc_admission_init(&admission, 1, &domain, 1, records, 2) == RC_ADMISSION_OK);
    assert(rc_admission_reserve(&admission, charge.producer, &footprint, &charge.token) == RC_ADMISSION_OK);
    owned = malloc(960);
    assert(owned);
    assert(rc_admission_materialize(&admission, charge.token, charge.producer, &footprint, &charge.token) ==
        RC_ADMISSION_OK);
    regular_payload_free(owned, &charge);
    assert(releases == 1 && !charge.token.ledger && !rc_admission_used_at(&admission, 0));
    puts("regular buffer host: actual admission ledger retired precise payload before destruction");
    return 0;
}
