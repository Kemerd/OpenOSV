// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// HipWorkspace.h - scratch memory and streams for AMD HIP GPU analyses,
// bound to the active HIP device on the calling thread.

#pragma once

#include "osv/core/Result.h"

#include <hip/hip_runtime_api.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace osv::render::hip {

/// Format a HIP runtime error for a Result message: "what: text (code)".
[[nodiscard]] std::string hipMessage(const char* what, hipError_t err);

/// Most workspaces one device may own at once.
inline constexpr int kMaxWorkspacesPerDevice = 4;

/// A device allocation that only ever grows.
class DeviceBlock {
public:
    DeviceBlock() = default;
    ~DeviceBlock();
    DeviceBlock(const DeviceBlock&) = delete;
    DeviceBlock& operator=(const DeviceBlock&) = delete;

    /// Make at least `bytes` available; contents are NOT preserved on growth.
    [[nodiscard]] Status ensure(std::size_t bytes, const char* what);

    [[nodiscard]] void* get() const noexcept { return m_ptr; }
    template <class T>
    [[nodiscard]] T* as() const noexcept {
        return static_cast<T*>(m_ptr);
    }
    [[nodiscard]] std::size_t capacity() const noexcept { return m_bytes; }

private:
    void* m_ptr = nullptr;
    std::size_t m_bytes = 0;
};

/// A page-locked host allocation that only ever grows, used to stage uploads
/// and downloads asynchronously on the workspace's stream.
class PinnedBlock {
public:
    PinnedBlock() = default;
    ~PinnedBlock();
    PinnedBlock(const PinnedBlock&) = delete;
    PinnedBlock& operator=(const PinnedBlock&) = delete;

    [[nodiscard]] Status ensure(std::size_t bytes, const char* what);

    [[nodiscard]] void* get() const noexcept { return m_ptr; }
    template <class T>
    [[nodiscard]] T* as() const noexcept {
        return static_cast<T*>(m_ptr);
    }

private:
    void* m_ptr = nullptr;
    std::size_t m_bytes = 0;
};

/// Everything one analysis call needs, owned by one HIP device.
struct Workspace {
    int device = -1;                  ///< HIP device ordinal.
    int multiprocessors = 0;          ///< Compute unit count of that device.
    hipStream_t ownStream = nullptr;  ///< Non-blocking stream created on that device.
    bool busy = false;                ///< Leased right now (guarded by the pool's mutex).

    // ---- Dense Inverse Search -------------------------------------------
    DeviceBlock pyramid[2];
    DeviceBlock blurTmp[2];
    DeviceBlock blurred[2];
    DeviceBlock gradX[2];
    DeviceBlock gradY[2];
    DeviceBlock patches[2];
    DeviceBlock flowU[2];
    DeviceBlock flowV[2];
    DeviceBlock flowTmp[4];
    DeviceBlock okMask;
    DeviceBlock okCount;

    // ---- band shading ----------------------------------------------------
    DeviceBlock bandArgs;
    DeviceBlock bandOut0;
    DeviceBlock bandOut1;
    DeviceBlock seamTable;
    DeviceBlock warpGrid;

    // ---- staging ---------------------------------------------------------
    PinnedBlock up;
    PinnedBlock down;
};

/// Exclusive use of one workspace for the duration of a call.
class WorkspaceLease {
public:
    WorkspaceLease() = default;
    WorkspaceLease(Workspace* ws, hipStream_t stream) noexcept : m_ws(ws), m_stream(stream) {}
    ~WorkspaceLease();
    WorkspaceLease(WorkspaceLease&& other) noexcept;
    WorkspaceLease& operator=(WorkspaceLease&& other) noexcept;
    WorkspaceLease(const WorkspaceLease&) = delete;
    WorkspaceLease& operator=(const WorkspaceLease&) = delete;

    [[nodiscard]] Workspace& ws() const noexcept { return *m_ws; }
    [[nodiscard]] hipStream_t stream() const noexcept { return m_stream; }
    [[nodiscard]] bool valid() const noexcept { return m_ws != nullptr; }

private:
    void release() noexcept;

    Workspace* m_ws = nullptr;
    hipStream_t m_stream = nullptr;
};

/// True when the AMD HIP runtime library (amdhip64_6.dll on Windows) is
/// loaded or loadable.  Checked before any delay-loaded HIP API call so
/// combined HIP+CUDA binaries report a clear message on NVIDIA-only systems.
[[nodiscard]] bool runtimeAvailable(std::string* reason = nullptr);

/// Lease a workspace owned by the HIP device currently active on this thread.
[[nodiscard]] Result<WorkspaceLease> acquireWorkspace(void* externalStream);

/// Return the currently active HIP device ordinal on this thread.
[[nodiscard]] Result<int> currentDevice();

}  // namespace osv::render::hip
