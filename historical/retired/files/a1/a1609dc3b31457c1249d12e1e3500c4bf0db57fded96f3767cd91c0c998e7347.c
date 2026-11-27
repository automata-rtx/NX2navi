#include <stdio.h>
#include "resource_core_registry.h"
int main(void) {
    printf("RcRegistryBindingObservation %zu %zu\n", sizeof(RcRegistryBindingObservation), _Alignof(RcRegistryBindingObservation));
    printf("RcRegistryBindingReceipt %zu %zu\n", sizeof(RcRegistryBindingReceipt), _Alignof(RcRegistryBindingReceipt));
    printf("RcRegistryBindingSchedule %zu %zu\n", sizeof(RcRegistryBindingSchedule), _Alignof(RcRegistryBindingSchedule));
    printf("RcRegistryCapture %zu %zu\n", sizeof(RcRegistryCapture), _Alignof(RcRegistryCapture));
    printf("RcRegistryChange %zu %zu\n", sizeof(RcRegistryChange), _Alignof(RcRegistryChange));
    printf("RcRegistryConfig %zu %zu\n", sizeof(RcRegistryConfig), _Alignof(RcRegistryConfig));
    printf("RcRegistryDiagnosticReason %zu %zu\n", sizeof(RcRegistryDiagnosticReason), _Alignof(RcRegistryDiagnosticReason));
    printf("RcRegistryDiagnosticSample %zu %zu\n", sizeof(RcRegistryDiagnosticSample), _Alignof(RcRegistryDiagnosticSample));
    printf("RcRegistryDiagnostics %zu %zu\n", sizeof(RcRegistryDiagnostics), _Alignof(RcRegistryDiagnostics));
    printf("RcRegistryHandle %zu %zu\n", sizeof(RcRegistryHandle), _Alignof(RcRegistryHandle));
    printf("RcRegistryImageBinding %zu %zu\n", sizeof(RcRegistryImageBinding), _Alignof(RcRegistryImageBinding));
    printf("RcRegistryObservation %zu %zu\n", sizeof(RcRegistryObservation), _Alignof(RcRegistryObservation));
    printf("RcRegistryPosition %zu %zu\n", sizeof(RcRegistryPosition), _Alignof(RcRegistryPosition));
    printf("RcRegistryReadObservation %zu %zu\n", sizeof(RcRegistryReadObservation), _Alignof(RcRegistryReadObservation));
    printf("RcRegistryReadSchedule %zu %zu\n", sizeof(RcRegistryReadSchedule), _Alignof(RcRegistryReadSchedule));
    printf("RcRegistryReadVersion %zu %zu\n", sizeof(RcRegistryReadVersion), _Alignof(RcRegistryReadVersion));
    printf("RcRegistryRecord %zu %zu\n", sizeof(RcRegistryRecord), _Alignof(RcRegistryRecord));
    printf("RcRegistryResult %zu %zu\n", sizeof(RcRegistryResult), _Alignof(RcRegistryResult));
    printf("RcRegistryScheduleChange %zu %zu\n", sizeof(RcRegistryScheduleChange), _Alignof(RcRegistryScheduleChange));
    printf("RcRegistryScope %zu %zu\n", sizeof(RcRegistryScope), _Alignof(RcRegistryScope));
    printf("RcRegistrySource %zu %zu\n", sizeof(RcRegistrySource), _Alignof(RcRegistrySource));
    printf("RcRegistryStats %zu %zu\n", sizeof(RcRegistryStats), _Alignof(RcRegistryStats));
    printf("RcRegistryVisibility %zu %zu\n", sizeof(RcRegistryVisibility), _Alignof(RcRegistryVisibility));
    printf("RcRegistryVisibilityMode %zu %zu\n", sizeof(RcRegistryVisibilityMode), _Alignof(RcRegistryVisibilityMode));
    printf("RcRegistryWrite %zu %zu\n", sizeof(RcRegistryWrite), _Alignof(RcRegistryWrite));
    printf("RcRegistryWriterKind %zu %zu\n", sizeof(RcRegistryWriterKind), _Alignof(RcRegistryWriterKind));
    return 0;
}
