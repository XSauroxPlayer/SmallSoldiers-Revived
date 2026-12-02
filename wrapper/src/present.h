#pragma once
#include <windows.h>

void present_config(const char *ini);
void present_install_hooks(HMODULE exe);
BOOL present_capture_mouse(void);
void input_install_hooks(HMODULE exe, BOOL exclusive_mouse, const char *ini);

/* Replaces the address of an imported function in mod's import table; *orig gets the old one. */
void hook_iat(HMODULE mod, const char *dll, const char *fn, void *repl, void **orig);
