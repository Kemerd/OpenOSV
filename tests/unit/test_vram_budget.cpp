// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// test_vram_budget.cpp - the arithmetic that decides how much video memory a
// clip's decoder may take.  No driver and no device: numbers in, numbers out.

#include "osv/video/GpuClipDecoder.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>

using osv::video::GpuClipDecoder;

namespace {

constexpr std::size_t kMiB = std::size_t{1} << 20;
constexpr std::size_t kGiB = std::size_t{1} << 30;
/// One frame pair at 8K (2 x 3840 x 3840 P010) and at 6K (2 x 3000 x 3000, in
/// rows of 6144 bytes).
constexpr std::size_t kSlot8k = std::size_t{7680} * 11520;
constexpr std::size_t kSlot6k = std::size_t{6144} * 9000;

}  // namespace

TEST_CASE("a card with room keeps its frame cache to the byte", "[video][budget]") {
    // Cards report a little less than what is printed on the box: 11 GB ones
    // 11019 or 11178 MiB, 12 GB ones 12282.  They are not small ones.
    for (const std::size_t total : {std::size_t{0}, 11019 * kMiB, 11178 * kMiB, 11 * kGiB, 12282 * kMiB, 16 * kGiB,
                                    24 * kGiB, 32 * kGiB}) {
        for (const std::size_t slot : {kSlot6k, kSlot8k}) {
            INFO("total " << (total >> 20) << " MiB, slot " << slot);
            CHECK(GpuClipDecoder::automaticCapBytes(total, slot) == GpuClipDecoder::kDefaultBudgetCapBytes);
            // And so does the budget, whatever is free.
            for (std::size_t freeBytes = 0; freeBytes <= 24 * kGiB; freeBytes += 256 * kMiB) {
                REQUIRE(GpuClipDecoder::automaticBudgetBytes(freeBytes, slot, total) ==
                        GpuClipDecoder::automaticBudgetBytes(freeBytes, slot));
            }
        }
    }
}

TEST_CASE("a small card's frame cache is an eighth of the card", "[video][budget]") {
    const auto slots = [](std::size_t freeBytes, std::size_t slot, std::size_t total) {
        return GpuClipDecoder::automaticBudgetBytes(freeBytes, slot, total) / slot;
    };
    // 8 GB with most of it free: 1 GiB, where it used to be 1.4.
    CHECK(GpuClipDecoder::automaticCapBytes(8 * kGiB, kSlot8k) == 1 * kGiB);
    CHECK(slots(7 * kGiB, kSlot8k, 8 * kGiB) == 12);
    CHECK(slots(7 * kGiB, kSlot6k, 8 * kGiB) == 19);
    // The cap only ever lowers: with little free the share of it still rules.
    CHECK(slots(3 * kGiB, kSlot8k, 8 * kGiB) == slots(3 * kGiB, kSlot8k, 0));
}

TEST_CASE("a small card keeps the slots decode-ahead needs", "[video][budget]") {
    for (const std::size_t total : {1 * kGiB, 2 * kGiB, 4 * kGiB, 6 * kGiB, 8 * kGiB, 10 * kGiB,
                                    GpuClipDecoder::kFullCapDeviceBytes - 1}) {
        for (const std::size_t slot : {kSlot6k, kSlot8k}) {
            INFO("total " << (total >> 20) << " MiB, slot " << slot);
            const std::size_t cap = GpuClipDecoder::automaticCapBytes(total, slot);
            CHECK(cap / slot >= GpuClipDecoder::kDecodeAheadSlots);
            CHECK(cap <= GpuClipDecoder::kDefaultBudgetCapBytes);
        }
    }
    // A slot so large that ten never fitted the full cap: nothing changes, and
    // an absurd one does not overflow into a tiny budget.
    for (const std::size_t slot : {200 * kMiB, 4 * kGiB, ~std::size_t{0}}) {
        CHECK(GpuClipDecoder::automaticCapBytes(4 * kGiB, slot) == GpuClipDecoder::kDefaultBudgetCapBytes);
    }
    CHECK(GpuClipDecoder::automaticBudgetBytes(3 * kGiB, 0, 4 * kGiB) == 0);
}

TEST_CASE("the room a decoder needs is the least it could ever open with", "[video][budget]") {
    // 790 MiB of surfaces and five frame pairs at 6K; 8K in proportion.
    CHECK(GpuClipDecoder::openBytes(3000, 3000) >> 20 == 1053);
    CHECK(GpuClipDecoder::openBytes(3840, 3840) >> 20 == 1716);

    struct Lens {
        std::uint32_t side;
        std::size_t slot;
    };
    for (const Lens lens : {Lens{3000, kSlot6k}, Lens{3840, kSlot8k}}) {
        INFO("lens " << lens.side);
        const std::size_t need = GpuClipDecoder::openBytes(lens.side, lens.side);
        const double area = static_cast<double>(lens.side) * lens.side / 9.0e6;
        const auto surfaces = static_cast<std::size_t>(static_cast<double>(GpuClipDecoder::kDecodeSurfaceBytes6k) * area);
        // A little under it, the memory left beside the surfaces held no
        // frame pair, so the open failed before this rule existed too.  (As
        // far as the surfaces are what they are taken for: 6K is measured,
        // 8K is scaled from it.)
        const std::size_t left = need - surfaces;
        CHECK(GpuClipDecoder::automaticBudgetBytes(left - 8 * kMiB, lens.slot) < lens.slot);
        CHECK(GpuClipDecoder::automaticBudgetBytes(left + 8 * kMiB, lens.slot) >= lens.slot);
    }

    // No size, no verdict.
    CHECK(GpuClipDecoder::openBytes(0, 3000) == 0);
    CHECK(GpuClipDecoder::openBytes(3000, 0) == 0);
}
