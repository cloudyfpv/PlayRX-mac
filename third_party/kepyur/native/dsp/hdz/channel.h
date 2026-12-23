// The channel of one antenna as the equalizer's gains (FrontEnd::equalize_symbol), from its scattered pilots:
// kepyur's estimate, with the comb carrier next to the adapter's DC taken from its neighbours and, in the narrow band,
// the rotations unwrapped along the channel's mean turn, and the adapter's DC filter taken out of the carriers near it
// (fpvDROID's: docs/development.md, HDZero, "The adapter's DC").
#pragma once
#include <algorithm>

#include "band.h"

namespace hdz {

// The adapter's DC among the band's carriers: where the samples' 0 Hz is, and the DC filter there (the 8812BU's DC
// canceller): a high pass of one pole, which a carrier u carriers from it gets as H = j u / (q + j u), q being the
// filter's corner in carriers. It turns the carriers next to the DC by up to 90 degrees, the two sides opposite ways,
// and takes their power: one carrier away (26 kHz in the wide band) about 3 dB and 45 degrees at the corner measured at
// 0 dB of gain (frontend.h kDcCornerHz). The scattered pilots are 8 carriers apart, too far apart to show it.
struct AdapterDc {
  float at;     // the samples' 0 Hz as a carrier of the band (EqIn::dc)
  float q = 0;  // the filter's corner in carriers; 0: the filter is left in (FrontEnd's dc_corner_hz)
  // The filter is undone by 1 / H = 1 - j q / u, held to kMost in size: nearer the DC than q / kMost the filter has
  // taken nearly all of the carrier, and what is left is mostly noise.
  static constexpr float kMost = 3;  // |1 / H| at most sqrt(10): 10 dB
  // 1 / H at carrier c is 1 + j undo(c); 0 with the filter left in.
  float undo(float c) const { return q > 0 ? -std::clamp(q / (c - at), -kMost, kMost) : 0.0f; }
};

// From the scattered pilots' sums over the channel window (per comb carrier: h2, the pilots squared, summed, and cnt,
// how many), in `band`, with the adapter's DC at dc. Per comb carrier: amp (113, the last repeated) and the rotation
// (ur, ui), of the channel without the DC filter; per carrier of the band (8 per comb gap, 896): g = exp(-i rot) /
// amplitude, with the DC filter taken out, and with a2 (or null) the amplitude squared, without the filter too (it is
// the same on both antennas' carriers, at the one DC their shared synthesizer gives them, so it would not move the
// weights between them). The filter is taken out of the carriers within 64 of the DC (channel.cpp kReach).
// (Separate arrays, not one struct of them: clang vectorises the a2 loop only where it can check them apart.)
void channel_gain(const float *h2r, const float *h2i, const float *cnt, AdapterDc dc, Band band, float *amp, float *ur,
                  float *ui, float *g_re, float *g_im, float *a2);

}  // namespace hdz
