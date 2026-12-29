// The channel of one antenna as the equalizer's gains (FrontEnd::equalize_symbol), from its scattered pilots.
//
// Every eighth carrier of the band (-444, -436 ... 444: the comb, 112 carriers) carries a scattered pilot in one symbol
// of four. A pilot is the same in every symbol that carries it: +-kPilotSize, by pilot_sign. So the pilots, their signs
// taken off, are the channel itself plus noise, and their mean over the symbols around the one equalized is the
// channel there: its size, its phase and which way up it is. (kepyur's estimate, and this one's until 2026-12-22, took
// the signs for unknown: it averaged the pilots squared and unwrapped the roots along the band. Where the channel had a
// notch, or turned fast, the wrong root turned every carrier from there on by 180 degrees; and a vote of the continual
// pilots had to say for each half of the band which way up it was.)
//
// MEASURED (docs/development.md, HDZero, "The scattered pilots"): the signs and the size are the same on the recordings
// of two VTXs and in 720p60, 1080p30, 540p90, 540p90 crop and the narrow band's 540p60.
#pragma once
#include <algorithm>
#include <array>
#include <complex>
#include <span>

namespace hdz {

// The pilots' size against the picture cells' mean (root mean square). (MEASURED: 1.324 to 1.336.)
inline constexpr float kPilotSize = 4.0f / 3;

// Their signs, by carrier from -444 on: the pseudo-random sequence s[c] = s[c - 2] ^ s[c - 11] (1: negative), DVB-T's
// pilots' sequence. The scattered pilots have every eighth of it, the continual ones (tables.h PILOTS) theirs.
inline constexpr std::array<float, 889> kPilotSign = [] {
  std::array<bool, 889> s{0, 1, 0, 1, 0, 1, 1, 0, 0, 0, 1};
  for (size_t c = 11; c < s.size(); c++) s[c] = s[c - 2] != s[c - 11];
  std::array<float, 889> sign{};
  for (size_t c = 0; c < s.size(); c++) sign[c] = s[c] ? -1.0f : 1.0f;
  return sign;
}();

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

// A symbol whose scattered pilots count: its band, carriers -444 to 444, and the quarter of the comb they are on (comb
// carriers ph, ph + 4 ...).
struct PilotSymbol {
  const std::complex<float> *band;
  int ph;
};

// Of the band's carriers from -444 on (8 per comb gap; the last 7 are past the band):
struct Channel {
  static constexpr int N = 896;
  float g_re[N], g_im[N];  // what a carrier is multiplied by to be the cell sent, the cells' mean power being 1
  float a2[N];             // the channel's power there, as the pilots have it (kPilotSize^2 of the cells')
  float power;             // its mean over the comb carriers; 0: none (channel_gain)
};

// The channel from the pilots of `symbols`: those received of the symbols around the ones it is for, with the
// adapter's DC at dc. The DC filter is taken out of the gains; a2 is the channel without it (it is the same on both
// antennas' carriers, at the one DC their shared synthesizer gives them, so it would not move the weights between
// them). When too few were received to have two comb carriers next to each other, power and a2 are 0 and the gains stay
// the last ones: the symbols they are for are noise.
void channel_gain(std::span<const PilotSymbol> symbols, AdapterDc dc, Channel &out);

}  // namespace hdz
