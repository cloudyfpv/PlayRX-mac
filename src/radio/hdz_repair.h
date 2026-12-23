// Play League: stray blocks taken out of a decoded HDZero picture. HDZero has no error correction and codes every
// block alone, so a wrong bit spoils one 8 x 8 square (or the colour of a 16 x 8 one) and nothing around it. The
// decoder's own hiding (dsp/hdz/blocks.h Hide) keeps back blocks the radio was unsure of; this takes the ones it was
// sure of and wrong: a block that breaks off from its neighbours on at least three sides, where what was shown there
// the frame before still fits them, is shown as it was then. Only pictures already shown are used: no delay.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace kp {

class BlockRepair {
 public:
  // Rows row0 <= r < row1 (8 lines each) of the w x h RGBX picture were just drawn: repaired in place. A picture comes
  // whole or in strips, top to bottom.
  void rows(uint8_t *rgbx, int w, int h, int row0, int row1);
  void clear() { _w = 0; }  // nothing before the next picture
  uint64_t repaired() const { return _repaired; }

 private:
  void block(uint8_t *px, int bx, int by, int bw, int row0, int row1, bool colour);
  std::vector<uint8_t> _before;  // the last picture as shown
  std::vector<uint8_t> _age[2];  // per block (luma, colour): frames in a row it was repaired
  int _w = 0, _h = 0;
  uint64_t _repaired = 0;
};

}  // namespace kp
