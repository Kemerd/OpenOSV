// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// HipWorkspace.cpp - per-device workspace pool behind AMD HIP GPU analyses.

#include "HipWorkspace.h"

#include "osv/core/Log.h"
#include "osv/render/HipRenderer.h"

#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace osv::render::hip {

namespace {

constexpr std::size_t kGrowQuantum = std::size_t{1} << 20;

[[nodiscard]] std::size_t roundUp(std::size_t bytes) noexcept {
    const std::size_t rem = bytes % kGrowQuantum;
    if (rem == 0) {
        return bytes;
    }
    const std::size_t pad = kGrowQuantum - rem;
    return bytes > static_cast<std::size_t>(-1) - pad ? bytes : bytes + pad;
}

class WorkspacePool {
public:
    Result<WorkspaceLease> acquire(int device, void* externalStream) {
        std::unique_lock<std::mutex> lock(m_mutex);
        for (;;) {
            int owned = 0;
            for (const std::unique_ptr<Workspace>& ws : m_all) {
                if (ws->device != device) {
                    continue;
                }
                ++owned;
                if (!ws->busy) {
                    ws->busy = true;
                    return leaseOf(ws.get(), externalStream);
                }
            }
            if (owned < kMaxWorkspacesPerDevice) {
                auto ws = std::make_unique<Workspace>();
                ws->device = device;
                if (hipDeviceGetAttribute(&ws->multiprocessors, hipDeviceAttributeMultiprocessorCount, device) !=
                    hipSuccess) {
                    ws->multiprocessors = 0;
                    (void)hipGetLastError();
                }
                const hipError_t err = hipStreamCreateWithFlags(&ws->ownStream, hipStreamNonBlocking);
                if (err != hipSuccess) {
                    return Error{ErrorCode::Gpu, hipMessage("hipStreamCreateWithFlags", err)};
                }
                ws->busy = true;
                Workspace* raw = ws.get();
                m_all.push_back(std::move(ws));
                log::debug("hip analyses: workspace {} created for HIP device {}", owned + 1, device);
                return leaseOf(raw, externalStream);
            }
            m_returned.wait(lock);
        }
    }

    void release(Workspace* ws) noexcept {
        if (ws == nullptr) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ws->busy = false;
        }
        m_returned.notify_all();
    }

private:
    static WorkspaceLease leaseOf(Workspace* ws, void* externalStream) {
        hipStream_t stream = externalStream != nullptr ? static_cast<hipStream_t>(externalStream) : ws->ownStream;
        return WorkspaceLease(ws, stream);
    }

    std::mutex m_mutex;
    std::condition_variable m_returned;
    std::vector<std::unique_ptr<Workspace>> m_all;
};

WorkspacePool& pool() {
    static WorkspacePool* instance = new WorkspacePool();  // intentionally leaked for safe shutdown
    return *instance;
}

}  // namespace

std::string hipMessage(const char* what, hipError_t err) {
    const char* text = hipGetErrorString(err);
    return std::string(what ? what : "hip") + ": " + (text ? text : "unknown") + " (" +
           std::to_string(static_cast<int>(err)) + ")";
}

// ---------------------------------------------------------------------------
//  DeviceBlock / PinnedBlock
// ---------------------------------------------------------------------------
DeviceBlock::~DeviceBlock() {
    if (m_ptr != nullptr) {
        (void)hipFree(m_ptr);
    }
}

Status DeviceBlock::ensure(std::size_t bytes, const char* what) {
    if (bytes == 0) {
        return failStatus(ErrorCode::InvalidArgument, std::string("hip workspace: zero-sized ") + what);
    }
    if (m_ptr != nullptr && bytes <= m_bytes) {
        return okStatus();
    }
    if (m_ptr != nullptr) {
        (void)hipFree(m_ptr);
        m_ptr = nullptr;
        m_bytes = 0;
    }
    const std::size_t want = roundUp(bytes);
    void* ptr = nullptr;
    const hipError_t err = hipMalloc(&ptr, want);
    if (err != hipSuccess || ptr == nullptr) {
        return failStatus(ErrorCode::Gpu, hipMessage((std::string("hipMalloc ") + what).c_str(), err));
    }
    m_ptr = ptr;
    m_bytes = want;
    return okStatus();
}

PinnedBlock::~PinnedBlock() {
    if (m_ptr != nullptr) {
        (void)hipHostFree(m_ptr);
    }
}

Status PinnedBlock::ensure(std::size_t bytes, const char* what) {
    if (bytes == 0) {
        return failStatus(ErrorCode::InvalidArgument, std::string("hip workspace: zero-sized ") + what);
    }
    if (m_ptr != nullptr && bytes <= m_bytes) {
        return okStatus();
    }
    if (m_ptr != nullptr) {
        (void)hipHostFree(m_ptr);
        m_ptr = nullptr;
        m_bytes = 0;
    }
    const std::size_t want = roundUp(bytes);
    void* ptr = nullptr;
    const hipError_t err = hipHostMalloc(&ptr, want, hipHostMallocPortable);
    if (err != hipSuccess || ptr == nullptr) {
        return failStatus(ErrorCode::Gpu, hipMessage((std::string("hipHostMalloc ") + what).c_str(), err));
    }
    m_ptr = ptr;
    m_bytes = want;
    return okStatus();
}

// ---------------------------------------------------------------------------
//  WorkspaceLease
// ---------------------------------------------------------------------------
WorkspaceLease::~WorkspaceLease() { release(); }

WorkspaceLease::WorkspaceLease(WorkspaceLease&& other) noexcept
    : m_ws(std::exchange(other.m_ws, nullptr)), m_stream(std::exchange(other.m_stream, nullptr)) {}

WorkspaceLease& WorkspaceLease::operator=(WorkspaceLease&& other) noexcept {
    if (this != &other) {
        release();
        m_ws = std::exchange(other.m_ws, nullptr);
        m_stream = std::exchange(other.m_stream, nullptr);
    }
    return *this;
}

void WorkspaceLease::release() noexcept {
    if (m_ws != nullptr) {
        if (m_stream != nullptr) {
            (void)hipStreamSynchronize(m_stream);
        }
        pool().release(m_ws);
        m_ws = nullptr;
        m_stream = nullptr;
    }
}

// ---------------------------------------------------------------------------
//  Entry points
// ---------------------------------------------------------------------------
bool runtimeAvailable(std::string* reason) {
#if defined(_WIN32)
    static const bool present = []() {
        if (::GetModuleHandleW(L"amdhip64_6.dll") != nullptr) {
            return true;
        }
        return ::LoadLibraryW(L"amdhip64_6.dll") != nullptr;
    }();
    if (!present) {
        if (reason != nullptr) {
            *reason = "AMD HIP runtime (amdhip64_6.dll) is not installed";
        }
        return false;
    }
    return true;
#else
    (void)reason;
    return true;
#endif
}

Result<int> currentDevice() {
    std::string why;
    if (!runtimeAvailable(&why)) {
        return Error{ErrorCode::Gpu, why};
    }
    int count = 0;
    hipError_t err = hipGetDeviceCount(&count);
    if (err != hipSuccess) {
        return Error{ErrorCode::Gpu, hipMessage("hipGetDeviceCount", err)};
    }
    if (count <= 0) {
        return Error{ErrorCode::Gpu, "no HIP devices"};
    }
    // Always bind this thread to the preferred/selected HIP device so worker
    // threads on hybrid laptops (where iGPU may be ordinal 0) never silently
    // run DIS flow, band shading, or flare removal on the wrong GPU.
    const int preferred = HipRenderer::preferredDeviceIndex();
    int device = -1;
    err = hipGetDevice(&device);
    if (err != hipSuccess || device != preferred) {
        err = hipSetDevice(preferred);
        if (err != hipSuccess) {
            return Error{ErrorCode::Gpu, hipMessage("hipSetDevice", err)};
        }
        device = preferred;
    }
    return device;
}

Result<WorkspaceLease> acquireWorkspace(void* externalStream) {
    OSV_TRY_ASSIGN(const int device, currentDevice());
    return pool().acquire(device, externalStream);
}

}  // namespace osv::render::hip
