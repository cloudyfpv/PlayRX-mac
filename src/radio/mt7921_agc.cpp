/* SPDX-License-Identifier: GPL-2.0-only
 * See mt_agc.h.
 */
#include "mt7921_agc.h"

#include <algorithm>
#include <cmath>

namespace arx {

void MtAgc::reset() {
    *this = MtAgc{};
}

void MtAgc::cut() {
    _init = false;
}

void MtAgc::process(int16_t *iq, size_t n) {
    for (size_t at = 0; at < n; at += kBlock) {
        const size_t m = std::min(n - at, kBlock);
        double sr = 0, si = 0, power = 0;
        for (size_t i = 0; i < m; ++i) {
            const float x = static_cast<float>(iq[2 * (at + i)]);
            const float y = static_cast<float>(iq[2 * (at + i) + 1]);
            sr += x; si += y;
            power += static_cast<double>(x) * x + static_cast<double>(y) * y;
        }
        const float dc_r = static_cast<float>(sr / m);
        const float dc_i = static_cast<float>(si / m);
        // Mode 0x11 carries a large static DC (~(-165,+152) LSB). Track it
        // slowly (~5 ms) so the offset does not dominate the AGC's power
        // reading, while the picture's own average brightness is preserved.
        if (!_init) { _dcR = dc_r; _dcI = dc_i; _init = true; }
        else { _dcR += (dc_r - _dcR) * 0.01f; _dcI += (dc_i - _dcI) * 0.01f; }

        // power is the sum of (I^2 + Q^2), so power/(2m) is the mean squared
        // value per component; the DC contribution to that mean is half the
        // squared DC magnitude. Subtracting the full magnitude would under-
        // estimate the AC RMS by up to 3 dB and over-drive the gain.
        const float rms = std::sqrt(std::max(0.0, power / (2 * m) -
                                   0.5 * (static_cast<double>(_dcR) * _dcR +
                                          static_cast<double>(_dcI) * _dcI)));
        // Feed-forward from this block's own envelope (no feedback lag, so no
        // overshoot and no clipping when the level rises again). A constant
        // envelope FM carrier has the same RMS whatever the picture, so this
        // tracks the antenna/multipath level without touching picture brightness.
        const float raw = kTarget / std::max(rms, 4.f);
        const float want = std::clamp(raw, kMinGain, kMaxGain);
        _limited = _limited || (raw >= kMaxGain) || (raw <= kMinGain);
        // Rise faster than fall so a deep fade is rescued before sync is lost,
        // while recovery does not pump the picture's brightness.
        const float a = want > _gain ? 0.35f : 0.20f;
        const float from = _gain;
        // Slew limit to +/-1.2 dB per block (~23 dB/ms): fast enough for
        // multipath fades, slow enough that the applied gain cannot itself
        // look like a brightness transient to the video demodulator.
        const float up = from * 1.1487f, down = from * 0.8705f;
        const float target = std::clamp(from + (want - from) * a, down, up);
        _gain = std::clamp(target, kMinGain, kMaxGain);
        const float step = (_gain - from) / static_cast<float>(m);
        float g = from;
        for (size_t i = 0; i < m; ++i) {
            g += step;
            // AC-coupled output: the measured RMS is DC-free, so the output
            // must be DC-free too. Adding the offset back would make the actual
            // output power differ from the loop's estimate whenever mode 0x11's
            // static DC is comparable to the signal, over-driving the gain and
            // clipping on weak signals.
            // Truncation instead of lround(): a libm call per sample cannot keep
            // up with 40 MSps (two chains) and would overrun the USB queue. The
            // half-LSB error is far below the FM noise floor.
            const float x = (static_cast<float>(iq[2 * (at + i)]) - _dcR) * g;
            const float y = (static_cast<float>(iq[2 * (at + i) + 1]) - _dcI) * g;
            iq[2 * (at + i)] = static_cast<int16_t>(std::clamp(static_cast<int>(x), -8190, 8190));
            iq[2 * (at + i) + 1] = static_cast<int16_t>(std::clamp(static_cast<int>(y), -8190, 8190));
        }
        _gainSum += _gain;
        _levelSum += std::max(1.f, rms);
        ++_blocks;
    }
}

MtAgc::Stats MtAgc::takeStats() {
    Stats s;
    if (_blocks) {
        s.gainDb = 20.f * std::log10(static_cast<float>(_gainSum / _blocks));
        s.inputDbfs = 20.f * std::log10(static_cast<float>(_levelSum / _blocks) / 8192.f);
        s.blocks = _blocks;
        s.limited = _limited;
    }
    _gainSum = _levelSum = 0;
    _blocks = 0;
    _limited = false;
    return s;
}

} // namespace arx
