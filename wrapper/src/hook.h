#pragma once
#include <windows.h>

enum Kind {
    K_DD1, K_DD2, K_DD4, K_DD7,
    K_SURF1, K_SURF2, K_SURF3, K_SURF4, K_SURF7,
    K_PAL, K_CLIP,
    K_D3D1, K_D3D2, K_DEV2, K_VP2, K_TEX1, K_TEX2, K_MAT2, K_LIGHT,
    K_COUNT
};

/* Patches the vtable of obj (once per vtable) so that every method call is logged. */
void hook_object(void *obj, int kind);
/* Writes the call count of every method that was called. */
void hook_summary(const char *why);
/* Writes the hooked calls in progress on the current thread (used by the crash handler). */
void hook_dump_thread_calls(void);
const char *iid_name(const GUID *iid);
/* Formats a DirectDraw surface description (DDSURFACEDESC or DDSURFACEDESC2). */
const char *fmt_sd(const void *desc);
