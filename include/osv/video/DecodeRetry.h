// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// DecodeRetry: when a clip that lost its GPU decoder may try it again.
//
// A clip leaves NVDEC for two kinds of reason.  Some are the clip's or the
// machine's (an 8-bit stream, no NVIDIA decoder) and never change.  Others
// pass: the card was full for a moment while the host switched timelines, or
// the driver hiccuped.  Host decoding is several times slower, so a passing
// reason must not cost the clip its GPU decoder for the rest of the session.
//
// This is only the clock: no GPU call, no lock (the owner's lock guards it).
// The waits double from kFirstWait to kLongestWait, and after kMaxFailures
// real attempts without a healthy spell between them it gives up, so a stream
// the GPU keeps failing on settles on the host.

#pragma once

#include <algorithm>
#include <chrono>
#include <optional>

namespace osv::video {

class DecodeRetry {
public:
    using Clock = std::chrono::steady_clock;

    static constexpr std::chrono::milliseconds kFirstWait{2000};
    static constexpr std::chrono::milliseconds kLongestWait{30000};
    /// On the GPU this long, a clip counts as healthy and starts afresh.
    static constexpr std::chrono::milliseconds kHealthySpell{60000};
    static constexpr int kMaxFailures = 6;

    /// The GPU decoder failed for a reason that may pass.
    void failed(Clock::time_point now) noexcept {
        endSpell(now);
        if (++m_failures >= kMaxFailures) {
            m_next.reset();
            return;
        }
        m_next = now + m_wait;
        m_wait = std::min(m_wait * 2, kLongestWait);
    }

    /// The clip has just been refused a decoder because the card was full.
    /// That says nothing about the clip, so it is not an attempt either: look
    /// again soon, however often it happens.  (A try made when there WAS room
    /// and that failed all the same is failed()'s.)
    void waitForRoom(Clock::time_point now) noexcept {
        endSpell(now);
        m_next = now + kFirstWait;
    }

    /// The memory is still short: look again soon.  Not an attempt, so it
    /// neither lengthens the wait nor counts towards giving up.
    void postpone(Clock::time_point now) noexcept {
        if (m_next) {
            m_next = now + kFirstWait;
        }
    }

    /// The reason is permanent: never again.
    void giveUp() noexcept { m_next.reset(); }

    /// The clip is back on the GPU decoder.
    void recovered(Clock::time_point now) noexcept {
        m_next.reset();
        m_recoveredAt = now;
    }

    /// Another attempt is planned (now or later).
    [[nodiscard]] bool pending() const noexcept { return m_next.has_value(); }
    /// The planned attempt's time has come.
    [[nodiscard]] bool due(Clock::time_point now) const noexcept { return m_next && now >= *m_next; }
    /// Attempts that failed since the last healthy spell.
    [[nodiscard]] int failures() const noexcept { return m_failures; }

private:
    /// The time on the GPU decoder is over; a long one wipes the slate.
    void endSpell(Clock::time_point now) noexcept {
        if (m_recoveredAt && now - *m_recoveredAt >= kHealthySpell) {
            m_failures = 0;
            m_wait = kFirstWait;
        }
        m_recoveredAt.reset();
    }

    std::optional<Clock::time_point> m_next;
    std::optional<Clock::time_point> m_recoveredAt;
    std::chrono::milliseconds m_wait = kFirstWait;
    int m_failures = 0;
};

}  // namespace osv::video
