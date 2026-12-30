// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// HipDelayLoad.cpp - Windows MSVC delay-load failure hook for amdhip64_6.dll.
//
// Combined HIP + CUDA builds (openosv-remix) delay-load both nvcuda.dll and
// amdhip64_6.dll so one executable launches cleanly on AMD-only, NVIDIA-only,
// and hybrid Windows systems.  Because clang++ -x hip emits static CRT
// constructors calling __hipRegisterFatBinary / __hipRegisterFunction before
// main(), this hook intercepts a missing amdhip64_6.dll and returns safe no-op
// stubs instead of raising ERROR_MOD_NOT_FOUND (0xC06D007E).

#if defined(_WIN32) && defined(OSV_HAVE_HIP)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <delayimp.h>

#include <cstring>

namespace {

void** stubRegisterFatBinary(const void*) { return nullptr; }
void stubVoid() {}
const char* stubErrorString(int) { return "AMD HIP runtime (amdhip64_6.dll) is not installed"; }
// hipErrorNoDevice == 100 in ROCm HIP headers.
int stubHipError() { return 100; }

FARPROC WINAPI hipDelayLoadFailureHook(unsigned dliNotify, PDelayLoadInfo pdli) {
    if (!pdli || !pdli->szDll || ::_strnicmp(pdli->szDll, "amdhip64", 8) != 0) {
        return nullptr;
    }
    if (dliNotify == dliFailLoadLib) {
        // Return a valid module handle (this executable) so delayhlp calls
        // GetProcAddress cleanly and dispatches into dliFailGetProc below.
        return reinterpret_cast<FARPROC>(::GetModuleHandleW(nullptr));
    }
    if (dliNotify == dliFailGetProc) {
        if (pdli->dlp.fImportByName && pdli->dlp.szProcName) {
            const char* fn = pdli->dlp.szProcName;
            if (std::strcmp(fn, "__hipRegisterFatBinary") == 0) {
                return reinterpret_cast<FARPROC>(&stubRegisterFatBinary);
            }
            if (std::strcmp(fn, "__hipUnregisterFatBinary") == 0 ||
                std::strcmp(fn, "__hipRegisterFunction") == 0 ||
                std::strcmp(fn, "__hipRegisterVar") == 0 ||
                std::strcmp(fn, "__hipRegisterManagedVar") == 0) {
                return reinterpret_cast<FARPROC>(&stubVoid);
            }
            if (std::strcmp(fn, "hipGetErrorString") == 0) {
                return reinterpret_cast<FARPROC>(&stubErrorString);
            }
        }
        return reinterpret_cast<FARPROC>(&stubHipError);
    }
    return nullptr;
}

}  // namespace

// MSVC delayimp global failure hook symbol.
extern "C" const PfnDliHook __pfnDliFailureHook2 = hipDelayLoadFailureHook;

#endif
