// Copyright 2016 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include "audio_core/interpolate.h"
#include "common/assert.h"

namespace AudioCore::AudioInterp {

// Calculations are done in fixed point with 24 fractional bits.
// (This is not verified. This was chosen for minimal error.)
constexpr u64 scale_factor = 1 << 24;
constexpr u64 scale_mask = scale_factor - 1;

/// Here we step over the input in steps of rate, until we consume all of the input.
/// Three adjacent samples are passed to fn each step.
template <typename Function>
static void StepOverSamples(State& state, StereoBuffer16& input, float rate, StereoFrame16& output,
                            std::size_t& outputi, Function fn) {
    ASSERT(rate > 0);

    const std::size_t input_size = input.size();
    if (input_size == 0)
        return;

    const u64 step_size = static_cast<u64>(rate * scale_factor);
    u64 fposition = state.fposition;
    std::size_t inputi = 0;

    // Track a 3-sample sliding window [x0, x1, x2] over the virtual sequence
    // {state.xn2, state.xn1, input[0], input[1], ...} to avoid mutating the front
    // of the deque and doing 3 random-access chunk lookups per output sample.
    const std::size_t virtual_size = input_size + 2;
    auto it = input.begin();
    std::array<s16, 2> x0 = state.xn2;
    std::array<s16, 2> x1 = state.xn1;
    std::array<s16, 2> x2 = *it++;
    std::size_t win_pos = 0;

    const auto advance_to = [&](std::size_t target) {
        const std::size_t delta = target - win_pos;
        if (delta == 0) {
            return;
        }
        if (delta == 1) {
            x0 = x1;
            x1 = x2;
            if (target + 2 < virtual_size) {
                x2 = *it++;
            }
        } else if (delta == 2) {
            x0 = x2;
            if (target + 1 < virtual_size) {
                x1 = *it++;
            }
            if (target + 2 < virtual_size) {
                x2 = *it++;
            }
        } else {
            const std::size_t skip = delta - 3;
            std::advance(it, static_cast<std::ptrdiff_t>(skip));
            x0 = *it++;
            x1 = *it++;
            if (target + 2 < virtual_size) {
                x2 = *it++;
            }
        }
        win_pos = target;
    };

    while (outputi < output.size()) {
        inputi = static_cast<std::size_t>(fposition >> 24);

        if (inputi + 2 >= virtual_size) {
            inputi = virtual_size - 2;
            break;
        }

        if (inputi != win_pos) {
            advance_to(inputi);
        }

        const u64 fraction = fposition & scale_mask;
        output[outputi++] = fn(fraction, x0, x1, x2);

        fposition += step_size;
    }

    if (inputi != win_pos) {
        advance_to(inputi);
    }

    state.xn2 = x0;
    state.xn1 = x1;
    state.fposition = fposition - inputi * scale_factor;

    if (inputi > 0) {
        input.erase(input.begin(), std::next(input.begin(), static_cast<std::ptrdiff_t>(inputi)));
    }
}

void None(State& state, StereoBuffer16& input, float rate, StereoFrame16& output,
          std::size_t& outputi) {
    StepOverSamples(
        state, input, rate, output, outputi,
        [](u64 fraction, const auto& x0, const auto& x1, const auto& x2) { return x0; });
}

void Linear(State& state, StereoBuffer16& input, float rate, StereoFrame16& output,
            std::size_t& outputi) {
    // Note on accuracy: Some values that this produces are +/- 1 from the actual firmware.
    StepOverSamples(state, input, rate, output, outputi,
                    [](u64 fraction, const auto& x0, const auto& x1, const auto& x2) {
                        // This is a saturated subtraction. (Verified by black-box fuzzing.)
                        s64 delta0 = std::clamp<s64>(x1[0] - x0[0], -32768, 32767);
                        s64 delta1 = std::clamp<s64>(x1[1] - x0[1], -32768, 32767);

                        return std::array<s16, 2>{
                            static_cast<s16>(x0[0] + fraction * delta0 / scale_factor),
                            static_cast<s16>(x0[1] + fraction * delta1 / scale_factor),
                        };
                    });
}

} // namespace AudioCore::AudioInterp
