// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// test_decode_retry.cpp - when a clip that lost its GPU decoder tries again.

#include "osv/video/DecodeRetry.h"

#include <catch2/catch_test_macros.hpp>

using osv::video::DecodeRetry;
using namespace std::chrono_literals;

namespace {
const DecodeRetry::Clock::time_point t0 = DecodeRetry::Clock::time_point{} + 1h;
}

TEST_CASE("a clip on its GPU decoder has no retry planned", "[video][retry]") {
    DecodeRetry retry;
    CHECK_FALSE(retry.pending());
    CHECK_FALSE(retry.due(t0 + 24h));
    // Nothing planned, so there is nothing to put off either.
    retry.postpone(t0);
    CHECK_FALSE(retry.pending());
}

TEST_CASE("a passing failure is retried, each time after a longer wait", "[video][retry]") {
    DecodeRetry retry;
    auto now = t0;
    for (const auto wait : {2s, 4s, 8s, 16s, 30s}) {
        retry.failed(now);
        INFO("wait " << wait.count() << " s");
        CHECK_FALSE(retry.due(now + wait - 1ms));
        CHECK(retry.due(now + wait));
        now += wait;
    }
    // The sixth in a row settles it.
    retry.failed(now);
    CHECK(retry.failures() == DecodeRetry::kMaxFailures);
    CHECK_FALSE(retry.pending());
}

TEST_CASE("waiting for memory never uses up the attempts", "[video][retry]") {
    DecodeRetry retry;
    retry.failed(t0);
    auto now = t0;
    for (int i = 0; i < 100; ++i) {
        now += 2s;
        REQUIRE(retry.due(now));
        retry.postpone(now);
        REQUIRE_FALSE(retry.due(now));
    }
    CHECK(retry.failures() == 1);
    CHECK(retry.due(now + 2s));
}

TEST_CASE("a full card never costs a clip its retries, however often it is full", "[video][retry]") {
    // Two clips on a card with room for one: at every cut the next one finds
    // it full, waits, and gets its decoder back a few seconds later.
    DecodeRetry retry;
    auto now = t0;
    for (int cut = 0; cut < 4 * DecodeRetry::kMaxFailures; ++cut) {
        INFO("cut " << cut);
        retry.waitForRoom(now);
        REQUIRE(retry.pending());
        REQUIRE_FALSE(retry.due(now + 2s - 1ms));
        REQUIRE(retry.due(now + 2s));
        now += 2s;
        retry.recovered(now);
        REQUIRE_FALSE(retry.pending());
        now += 3s;
    }
    CHECK(retry.failures() == 0);

    // Real failures count as before, and waiting between them hides none.
    for (int i = 1; i < DecodeRetry::kMaxFailures; ++i) {
        retry.failed(now);
        REQUIRE(retry.failures() == i);
        retry.recovered(now + 1s);
        retry.waitForRoom(now + 2s);
        now += 3s;
    }
    retry.failed(now);
    CHECK_FALSE(retry.pending());
}

TEST_CASE("time spent waiting for room is no healthy spell", "[video][retry]") {
    DecodeRetry retry;
    retry.failed(t0);
    retry.recovered(t0 + 2s);
    // Three seconds on the GPU, then two minutes on the host.
    retry.waitForRoom(t0 + 5s);
    retry.failed(t0 + 125s);
    CHECK(retry.failures() == 2);
}

TEST_CASE("a healthy spell starts afresh, a short one does not", "[video][retry]") {
    DecodeRetry retry;
    retry.failed(t0);
    retry.failed(t0 + 2s);
    retry.recovered(t0 + 6s);
    CHECK_FALSE(retry.pending());

    SECTION("failed again at once: the waits go on growing") {
        retry.failed(t0 + 7s);
        CHECK(retry.failures() == 3);
        CHECK_FALSE(retry.due(t0 + 14s));
        CHECK(retry.due(t0 + 15s));
    }
    SECTION("failed after a minute of good frames: back to the first wait") {
        retry.failed(t0 + 66s);
        CHECK(retry.failures() == 1);
        CHECK(retry.due(t0 + 68s));
    }
}

TEST_CASE("a permanent reason ends the retries", "[video][retry]") {
    DecodeRetry retry;
    retry.failed(t0);
    retry.giveUp();
    CHECK_FALSE(retry.pending());
    CHECK_FALSE(retry.due(t0 + 24h));
}
