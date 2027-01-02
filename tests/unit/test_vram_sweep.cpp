// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// test_vram_sweep.cpp - which idle clips give their video memory back.

#include "osv/video/VramSweep.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

using namespace osv::video;
using namespace std::chrono_literals;

namespace {

constexpr std::size_t kGiB = std::size_t{1} << 30;
constexpr std::size_t kPlenty = 8 * kGiB;
constexpr std::size_t kShort = 1 * kGiB;

/// A clip that holds decoders on a card with `freeBytes` left.
VramClip clip(std::chrono::milliseconds idle, std::optional<std::size_t> freeBytes) {
    VramClip c;
    c.idle = idle;
    c.holdsDecoder = true;
    c.freeBytes = freeBytes;
    return c;
}

/// The clip a frame is being made of.
VramClip rendering() {
    VramClip c = clip(0ms, kShort);
    c.current = true;
    return c;
}

/// "T0 R1" for a plan: what is asked of which clip, in order.  A step taken
/// whatever the card has left carries a '!'.
std::string text(const std::vector<VramStep>& plan) {
    std::string out;
    for (const VramStep& s : plan) {
        out += out.empty() ? "" : " ";
        out += s.action == VramAction::Trim ? "T" : "R";
        out += std::to_string(s.clip);
        out += s.forRoom ? "" : "!";
    }
    return out;
}

}  // namespace

TEST_CASE("with memory to spare only a clip idle for a minute is closed", "[video][idle]") {
    const std::vector<VramClip> clips{clip(0ms, kPlenty), clip(59999ms, kPlenty), clip(60s, kPlenty),
                                      clip(5min, kPlenty)};
    // The longest idle first.
    CHECK(text(planVramSweep(clips)) == "R3! R2!");
}

TEST_CASE("the clip being rendered is never chosen", "[video][idle]") {
    // However old its stamp is and however short the card: a render that took
    // minutes to get going must not lose its decoder on the way in.
    for (const std::size_t freeBytes : {kPlenty, kShort, std::size_t{0}}) {
        for (const auto idle : {0ms, 2000ms, 60000ms, 86400000ms}) {
            VramClip current = clip(idle, freeBytes);
            current.current = true;
            CHECK(planVramSweep(std::vector<VramClip>{current}).empty());
            const auto plan = planVramSweep(std::vector<VramClip>{clip(3s, kShort), current, clip(90s, kPlenty)});
            CHECK(text(plan) == "R2! T0 R0");
        }
    }
}

TEST_CASE("on a short card clips idle for two seconds make room, caches before decoders", "[video][idle]") {
    const std::vector<VramClip> clips{clip(1999ms, kShort), clip(2s, kShort), clip(10s, kShort), clip(4s, kShort),
                                      rendering()};
    CHECK(text(planVramSweep(clips)) == "T2 T3 T1 R2 R3 R1");
}

TEST_CASE("a clip idle for a minute goes first and is not trimmed on the way", "[video][idle]") {
    const std::vector<VramClip> clips{clip(5s, kShort), clip(61s, kShort), rendering()};
    CHECK(text(planVramSweep(clips)) == "R1! T0 R0");
}

TEST_CASE("what a standing playhead shows keeps its decoders for a minute", "[video][idle]") {
    // Nothing is being rendered: the clip asked for last is the picture on the
    // monitor.  Closing it would make the next touch of a control wait for a
    // new decoder - and on a full card perhaps not get one.
    CHECK(text(planVramSweep(std::vector<VramClip>{clip(10s, kShort)})) == "T0");
    CHECK(text(planVramSweep(std::vector<VramClip>{clip(59999ms, kShort)})) == "T0");
    CHECK(text(planVramSweep(std::vector<VramClip>{clip(60s, kShort)})) == "R0!");

    // The clip cut away from, two seconds before the last frame, goes...
    CHECK(text(planVramSweep(std::vector<VramClip>{clip(12s, kShort), clip(10s, kShort)})) == "T0 T1 R0");
    // ...and the other half of a transition, asked for a moment earlier, stays.
    CHECK(text(planVramSweep(std::vector<VramClip>{clip(11999ms, kShort), clip(10s, kShort)})) == "T0 T1");

    // Also when the picture's own clip has nothing to give: it still says when
    // the last request was.
    VramClip empty;
    empty.idle = 10s;
    CHECK(text(planVramSweep(std::vector<VramClip>{clip(12s, kShort), empty})) == "T0 R0");
}

TEST_CASE("after a pause the picture comes back one clip at a time", "[video][idle]") {
    // The playhead stood on a transition for ten seconds and a control moves:
    // the first half is being rendered, the second gets its request next.
    VramClip first = rendering();
    first.resumed = 0ms;
    first.pausedAt = 10s;
    CHECK(text(planVramSweep(std::vector<VramClip>{first, clip(10s, kShort)})) == "T1");
    CHECK(text(planVramSweep(std::vector<VramClip>{first, clip(11999ms, kShort)})) == "T1");
    CHECK(text(planVramSweep(std::vector<VramClip>{first, clip(8001ms, kShort)})) == "T1");

    // The timer may look between the two requests, when nothing is rendered.
    VramClip between = clip(100ms, kShort);
    between.resumed = 100ms;
    between.pausedAt = 10100ms;
    CHECK(text(planVramSweep(std::vector<VramClip>{between, clip(10s, kShort)})) == "T1");

    // Two seconds on, a clip that got no request is not in the picture.
    first.resumed = 2s;
    first.pausedAt = 12s;
    CHECK(text(planVramSweep(std::vector<VramClip>{first, clip(12s, kShort)})) == "T1 R1");

    // A jump to a clip last seen long before, or never: the old one goes at
    // once, so that the new one has its room.
    first.resumed = 0ms;
    first.pausedAt = 50s;
    CHECK(text(planVramSweep(std::vector<VramClip>{first, clip(10s, kShort)})) == "T1 R1");
    CHECK(text(planVramSweep(std::vector<VramClip>{rendering(), clip(10s, kShort)})) == "T1 R1");

    // It never saves a clip from its minute.
    first.pausedAt = 60s;
    CHECK(text(planVramSweep(std::vector<VramClip>{first, clip(60s, kShort)})) == "R1!");
}

TEST_CASE("the floor is exact, and each clip answers for its own card", "[video][idle]") {
    const VramSweepRules rules;
    CHECK(vramShort(clip(3s, rules.floorBytes - 1), rules));
    CHECK_FALSE(vramShort(clip(3s, rules.floorBytes), rules));
    // Two cards, one full: only the clips on the full one are asked.
    CHECK(text(planVramSweep(std::vector<VramClip>{clip(9s, kPlenty), clip(3s, kShort), rendering()})) == "T1 R1");
    // A card nobody could measure is not a short one.
    CHECK(planVramSweep(std::vector<VramClip>{clip(9s, std::nullopt)}).empty());
}

TEST_CASE("a clip without a decoder has nothing to give", "[video][idle]") {
    VramClip empty;
    empty.idle = 1h;
    empty.freeBytes = 0;
    CHECK(planVramSweep(std::vector<VramClip>{empty}).empty());
    CHECK(planVramSweep(std::vector<VramClip>{}).empty());
}

TEST_CASE("clips the host looks after are only trimmed, and only on a short card", "[video][idle]") {
    VramSweepRules rules;
    rules.trimOnly = true;
    const std::vector<VramClip> clips{clip(1s, kShort), clip(3s, kShort), clip(2min, kShort), clip(2min, kPlenty)};
    CHECK(text(planVramSweep(clips, rules)) == "T2 T1");
}
