# fpvDROID's analog decoder

`native/` is part of [fpvDROID](https://github.com/Auburn/fpvDROID) by Auburn (GPL-2.0), commit a20f82d (2026-12-23):
its analog video decoder (`native/dsp`) and the combining of an adapter's two antennas (`native/radio`). It is what the
"fpvDROID" choice of the Antennas drop-down uses. The app reaches it through `src/radio/fpvd.h` alone.

It lives beside kepyur's decoder, which it grew from and shares most names with, so it is built with its namespace
`kp` renamed (`-Dkp=kp_fpvd`, CMakeLists.txt here). Its logging goes to the app's log (`src/radio/fpvd.cpp`).

What was changed in it is `patches/fpvdroid-0001-playrx.patch` (marked "Play RX" in the source): each line handed out as
it is drawn (the low latency window), the camera's widescreen signal (`native/dsp/vbi_shape.h`), and whether the lock
is only coasting. To move to a newer fpvDROID: copy the same files over and apply the patch.
