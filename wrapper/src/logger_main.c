/* ddraw.dll proxy that logs how the game uses DirectDraw / Direct3D; everything is passed to the system ddraw.dll. */
#define CINTERFACE
#include <windows.h>
#include <ddraw.h>
#include <psapi.h>
#include <intrin.h>
#include "hook.h"
#include "log.h"

static HMODULE g_real;
static LONG g_crashes;

static FARPROC real_proc(const char *name)
{
    if (!g_real) {
        char path[MAX_PATH];
        GetSystemDirectoryA(path, MAX_PATH);
        lstrcatA(path, "\\ddraw.dll");
        g_real = LoadLibraryA(path);
        log_line("loaded %s -> %p", path, g_real);
        if (!g_real) ExitProcess(2);
    }
    FARPROC p = GetProcAddress(g_real, name);
    if (!p) log_line("system ddraw.dll has no %s", name);
    return p;
}

/* ---- exports we only pass on ---- */

static const char *const fwd_names[] = {
    "AcquireDDThreadLock", "CompleteCreateSysmemSurface", "D3DParseUnknownCommand", "DDGetAttachedSurfaceLcl",
    "DDInternalLock", "DDInternalUnlock", "DSoundHelp", "DirectDrawCreateClipper", "DirectDrawEnumerateExA",
    "DirectDrawEnumerateExW", "DirectDrawEnumerateW", "DllCanUnloadNow", "DllGetClassObject", "GetDDSurfaceLocal",
    "GetOLEThunkData", "GetSurfaceFromDC", "RegisterSpecialCase", "ReleaseDDThreadLock", "SetAppCompatData",
};
static FARPROC fwd_procs[ARRAYSIZE(fwd_names)];

FARPROC __cdecl fwd_resolve(int i)
{
    if (!fwd_procs[i]) {
        fwd_procs[i] = real_proc(fwd_names[i]);
        log_line("forwarding %s", fwd_names[i]);
    }
    return fwd_procs[i];
}

#define FWD(i, name) __declspec(naked) void fwd_##name(void) \
    { __asm push i __asm call fwd_resolve __asm add esp, 4 __asm jmp eax }
FWD(0, AcquireDDThreadLock)
FWD(1, CompleteCreateSysmemSurface)
FWD(2, D3DParseUnknownCommand)
FWD(3, DDGetAttachedSurfaceLcl)
FWD(4, DDInternalLock)
FWD(5, DDInternalUnlock)
FWD(6, DSoundHelp)
FWD(7, DirectDrawCreateClipper)
FWD(8, DirectDrawEnumerateExA)
FWD(9, DirectDrawEnumerateExW)
FWD(10, DirectDrawEnumerateW)
FWD(11, DllCanUnloadNow)
FWD(12, DllGetClassObject)
FWD(13, GetDDSurfaceLocal)
FWD(14, GetOLEThunkData)
FWD(15, GetSurfaceFromDC)
FWD(16, RegisterSpecialCase)
FWD(17, ReleaseDDThreadLock)
FWD(18, SetAppCompatData)

/* ---- exports we log ---- */

static const char *caller_of(void *ret)
{
    HMODULE m;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, ret, &m)) {
        GetModuleBaseNameA(GetCurrentProcess(), m, name, sizeof name);
        return fmt("%s+0x%lx", name, (unsigned long)((BYTE *)ret - (BYTE *)m));
    }
    return fmt("%p", ret);
}

HRESULT WINAPI px_DirectDrawCreate(GUID *guid, IDirectDraw **dd, IUnknown *outer)
{
    HRESULT hr = ((HRESULT(WINAPI *)(GUID *, IDirectDraw **, IUnknown *))real_proc("DirectDrawCreate"))(guid, dd, outer);
    log_line("DirectDrawCreate(%s) from %s => 0x%08lx -> %p", fmt_guid(guid), caller_of(_ReturnAddress()),
             (unsigned long)hr, SUCCEEDED(hr) ? *dd : NULL);
    if (SUCCEEDED(hr)) hook_object(*dd, K_DD1);
    return hr;
}

HRESULT WINAPI px_DirectDrawCreateEx(GUID *guid, void **dd, REFIID iid, IUnknown *outer)
{
    HRESULT hr = ((HRESULT(WINAPI *)(GUID *, void **, REFIID, IUnknown *))real_proc("DirectDrawCreateEx"))(guid, dd, iid, outer);
    log_line("DirectDrawCreateEx(%s, %s) from %s => 0x%08lx -> %p", fmt_guid(guid), iid_name(iid),
             caller_of(_ReturnAddress()), (unsigned long)hr, SUCCEEDED(hr) ? *dd : NULL);
    if (SUCCEEDED(hr)) hook_object(*dd, K_DD7);
    return hr;
}

typedef struct { LPDDENUMCALLBACKA cb; void *ctx; } EnumCtx;

static BOOL WINAPI enum_drivers_cb(GUID *guid, LPSTR desc, LPSTR name, void *ctx)
{
    EnumCtx *e = ctx;
    BOOL r = e->cb(guid, desc, name, e->ctx);
    log_line("  driver %s \"%s\" \"%s\" -> game returns %d", fmt_guid(guid), desc, name, r);
    return r;
}

HRESULT WINAPI px_DirectDrawEnumerateA(LPDDENUMCALLBACKA cb, void *ctx)
{
    EnumCtx e = { cb, ctx };
    log_line("DirectDrawEnumerateA from %s", caller_of(_ReturnAddress()));
    HRESULT hr = ((HRESULT(WINAPI *)(LPDDENUMCALLBACKA, void *))real_proc("DirectDrawEnumerateA"))(enum_drivers_cb, &e);
    log_line("DirectDrawEnumerateA => 0x%08lx", (unsigned long)hr);
    return hr;
}

/* ---- crash report ---- */

static LONG CALLBACK on_exception(EXCEPTION_POINTERS *ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_STACK_OVERFLOW)
        return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedIncrement(&g_crashes) > 3) return EXCEPTION_CONTINUE_SEARCH;
    const CONTEXT *c = ep->ContextRecord;
    const ULONG_PTR *info = ep->ExceptionRecord->ExceptionInformation;
    log_line("EXCEPTION 0x%08lx at %s (%s address %p)", code, caller_of(ep->ExceptionRecord->ExceptionAddress),
             info[0] == 1 ? "writing" : info[0] == 8 ? "executing" : "reading", (void *)info[1]);
    log_line("  eax %08lx ebx %08lx ecx %08lx edx %08lx esi %08lx edi %08lx ebp %08lx esp %08lx",
             c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp);
    const ULONG_PTR *sp = (const ULONG_PTR *)c->Esp;
    for (int i = 0; i < 64; i++) { /* likely return addresses on the stack */
        HMODULE m;
        if (!IsBadReadPtr(sp + i, 4) &&
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (void *)sp[i], &m))
            log_line("  stack[%d] %s", i, caller_of((void *)sp[i]));
    }
    hook_dump_thread_calls();
    hook_summary("exception");
    return EXCEPTION_CONTINUE_SEARCH;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void *reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        log_open();
        char exe[MAX_PATH];
        GetModuleFileNameA(NULL, exe, MAX_PATH);
        log_line("ddraw logger attached to %s", exe);
        AddVectoredExceptionHandler(1, on_exception);
    } else if (reason == DLL_PROCESS_DETACH) {
        hook_summary("exit");
        log_close();
    }
    return TRUE;
}
