// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// VramSweep: which idle clips give their video memory back, and in what order.
//
// A clip that plays keeps two NVDEC decoders and a cache of decoded frames on
// the card: 1 to 2.8 GB of it, depending on the recording.  That is what makes
// stepping around in the clip instant, and it is wasted on a clip nobody looks
// at.  A timeline with a dozen clips on it fills any card that way.
//
// This is only the decision: no GPU call, no lock, no clock.  The owner of the
// clips (the importer's engine) says how long each has been idle and how much
// memory its card has left, and carries the steps out.
//
//   * Plenty of memory: only clips idle for a minute are closed.
//   * Short of memory: clips idle for two seconds are asked too, the one idle
//     longest first.  First every one of them drops its cached frames but a
//     few; only then are decoders closed (the clip's next frame pays for a new
//     decoder and for the way from the last key frame).  The owner measures
//     the card again before each of these steps and stops as soon as there is
//     enough.
//   * The clip being rendered is never on the list.
//   * Nobody rendering anything does not mean nothing is on screen: a playhead
//     left standing asks for no frames.  What was asked for last is what it
//     stands on, so those clips drop cached frames but keep their decoders
//     until the minute is up.
//   * The first request after such a pause comes from ONE of the clips in the
//     picture.  The others get theirs a moment later, so for two seconds the
//     clips that were asked together with it before the pause count as on
//     screen too.

#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace osv::video {

/// One clip, as the sweep sees it.
struct VramClip {
    /// Time since the host last asked it for a frame.
    std::chrono::milliseconds idle{0};
    /// Time since its requests began again after a pause, and since the last
    /// one before that pause.  Empty for a clip that never paused.
    std::optional<std::chrono::milliseconds> resumed;
    std::optional<std::chrono::milliseconds> pausedAt;
    /// The clip a frame is being made of right now.
    bool current = false;
    /// It holds GPU decoders that may be closed.
    bool holdsDecoder = false;
    /// Free memory of the card its decoders are on; empty when nobody knows,
    /// which is never taken for "short".
    std::optional<std::size_t> freeBytes;
};

/// When a sweep acts.
struct VramSweepRules {
    /// Idle this long, a clip's decoders go whatever the card has left.
    std::chrono::milliseconds idleRelease{60000};
    /// Idle this long, a clip is asked while its card is short.  A transition
    /// or a picture-in-picture asks for all its clips on every frame, so two
    /// seconds without a request WHILE ANOTHER CLIP GOT ONE mean the clip is
    /// not on screen, and its decoders may go too.
    std::chrono::milliseconds idleUnderPressure{2000};
    /// Less free memory than this is short.
    std::size_t floorBytes = std::size_t{2} << 30;
    /// Only drop cached frames, and only on a short card: for clips whose
    /// decoders have an owner of their own (the host's quiet and close).
    bool trimOnly = false;
};

/// What one step asks of a clip.
enum class VramAction : std::uint8_t {
    Trim,     ///< Drop the cached frames but a few; the decoders stay.
    Release,  ///< Close the decoders; the next frame opens them again.
};

/// One step of a plan.
struct VramStep {
    std::size_t clip = 0;                     ///< Index into the clips given.
    VramAction action = VramAction::Release;
    /// Taken only to make room: skip it once the clip's card has enough again.
    bool forRoom = false;
};

/// @brief True when `clip`'s card is known to have less than the floor left.
[[nodiscard]] inline bool vramShort(const VramClip& clip, const VramSweepRules& rules) noexcept {
    return clip.freeBytes.has_value() && *clip.freeBytes < rules.floorBytes;
}

/// @brief The steps of one sweep, in the order to take them.
///
/// Clips idle for VramSweepRules::idleRelease come first and unconditionally;
/// then, for clips on a short card, every trim; then the releases, which leave
/// out the clips still on screen.  Within each group the longest idle clip
/// goes first (equal ages keep their order).
///
/// @param clips  Every clip, including the one being rendered (marked so).
/// @param rules  The ages and the floor.
/// @return The plan; empty when nothing has to go.
[[nodiscard]] inline std::vector<VramStep> planVramSweep(std::span<const VramClip> clips,
                                                         const VramSweepRules& rules = {}) {
    // ---- who may be asked at all, longest idle first -------------------------
    std::vector<std::size_t> order;
    order.reserve(clips.size());
    for (std::size_t i = 0; i < clips.size(); ++i) {
        if (!clips[i].current && clips[i].holdsDecoder) {
            order.push_back(i);
        }
    }
    std::stable_sort(order.begin(), order.end(),
                     [clips](std::size_t a, std::size_t b) { return clips[a].idle > clips[b].idle; });

    // ---- what is on screen ---------------------------------------------------
    // Everything asked for within two seconds of the newest request.  During a
    // render that is the render itself; with the playhead standing it is the
    // picture it stands on, however long ago that was made.
    std::chrono::milliseconds newest = std::chrono::milliseconds::max();
    for (const VramClip& clip : clips) {
        newest = std::min(newest, clip.current ? std::chrono::milliseconds{0} : clip.idle);
    }
    // After a pause the picture comes back one clip at a time: a clip that was
    // asked together with one that has only just resumed is still part of it.
    const auto wasShownWith = [&](const VramClip& clip, const VramClip& other) {
        return other.resumed && other.pausedAt && *other.resumed < rules.idleUnderPressure &&
               std::chrono::abs(clip.idle - *other.pausedAt) < rules.idleUnderPressure;
    };
    const auto onScreen = [&](std::size_t i) {
        return clips[i].idle - newest < rules.idleUnderPressure ||
               std::any_of(clips.begin(), clips.end(),
                           [&](const VramClip& other) { return wasShownWith(clips[i], other); });
    };

    std::vector<VramStep> plan;
    // ---- idle for good: closed whatever the card has left --------------------
    const auto idleForGood = [&](std::size_t i) { return !rules.trimOnly && clips[i].idle >= rules.idleRelease; };
    for (const std::size_t i : order) {
        if (idleForGood(i)) {
            plan.push_back(VramStep{i, VramAction::Release, false});
        }
    }
    // ---- a short card: caches before decoders --------------------------------
    for (const VramAction action : {VramAction::Trim, VramAction::Release}) {
        if (action == VramAction::Release && rules.trimOnly) {
            break;
        }
        for (const std::size_t i : order) {
            if (idleForGood(i) || clips[i].idle < rules.idleUnderPressure || !vramShort(clips[i], rules)) {
                continue;
            }
            if (action == VramAction::Trim || !onScreen(i)) {
                plan.push_back(VramStep{i, action, true});
            }
        }
    }
    return plan;
}

}  // namespace osv::video
