// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// HipAnalysisInternal.h - declarations shared between the host files of the
// AMD HIP GPU analyses.

#pragma once

#include "osv/render/FlowBackend.h"

#include <memory>

namespace osv::render::hip {

/// The factory installed for FlowBackendKind::ClassicalHip.  Never null.
std::unique_ptr<FlowBackend> makeHipDisFlowBackend(const FlowBackendParams& params);

/// Clear this thread's HIP "last error" before starting an analysis launch.
void clearStaleHipError() noexcept;

}  // namespace osv::render::hip
