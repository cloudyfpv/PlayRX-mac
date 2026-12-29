/* SPDX-License-Identifier: GPL-2.0-only
 *
 * Slow automatic level control for the MT7921AU IQ stream (both single-chain
 * and BIRRIASDR_CHAIN_BOTH).
 *
 * BirriaSDR's manual gain forces the streamed LNA/LPF/digital stages, but its
 * own notes state that manual mode is not proven to freeze every internal gain
 * loop. In live captures the received level can move by ~25 dB as the antenna
 * is turned or as nearby objects change the multipath; the FM picture then
 * loses sync and contrast whenever the level drops. A slow envelope tracker
 * keeps the level presented to the demodulator steady without touching the
 * video modulation itself (the tracker's time constant is far longer than a
 * video line), and without clipping on strong signals.
 */
#pragma once
#include <cstddef>
#include <cstdint>

namespace arx {

class MtAgc {
public:
    // 2048 pairs at 40 MS/s = 51.2 us, comparable to one video line; the
    // gain loop time constant below is several lines long so it cannot follow
    // the picture's own brightness modulation.
    static constexpr size_t kBlock = 2048;
    static constexpr float kTarget = 2700.f;  // ~ -9.6 dBFS of the 8192 full scale
    // Wide enough to hold -9.6 dBFS even when multipath fades the input to
    // -40 dBFS (live logs reached -37.9 dBFS and hit the former 6.5x ceiling).
    static constexpr float kMinGain = 0.20f, kMaxGain = 40.0f;

    void reset();
    void cut();
    // iq: interleaved int16 I,Q, n sample pairs, modified in place.
    void process(int16_t *iq, size_t n);
    // Average applied gain (linear) and measured input level (dBFS) since last call.
    struct Stats {
        float gainDb = 0;
        float inputDbfs = -99;
        size_t blocks = 0;
        bool limited = false;
    };
    Stats takeStats();

private:
    float _dcR = 0, _dcI = 0;
    float _gain = 1.f;
    bool _init = false;
    double _gainSum = 0, _levelSum = 0;
    size_t _blocks = 0;
    bool _limited = false;
};

} // namespace arx
