# fpvDROID's analog decoder (see README.md) and the app's bridge to it, src/radio/fpvd.cpp
set(FPVD_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
add_library(fpvd STATIC ${FPVD_ROOT}/src/radio/fpvd.cpp
            native/dsp/video.cpp native/dsp/acquire.cpp native/dsp/burst_lock.cpp native/dsp/carrier_lines.cpp
            native/dsp/carrier_span.cpp native/dsp/carrier_strength.cpp native/dsp/carrier_track.cpp
            native/dsp/colour_cells.cpp native/dsp/channel_filter.cpp native/dsp/dc_restore.cpp
            native/dsp/deinterlace.cpp native/dsp/demod.cpp native/dsp/discriminator.cpp native/dsp/drawn_levels.cpp
            native/dsp/even_fir.cpp native/dsp/field_rhythm.cpp native/dsp/filter_colour.cpp native/dsp/fold.cpp
            native/dsp/frame_comb.cpp native/dsp/front_end.cpp native/dsp/half_demod.cpp native/dsp/line_clock.cpp
            native/dsp/line_draw.cpp native/dsp/line_hold.cpp native/dsp/line_separator.cpp native/dsp/noise_filter.cpp
            native/dsp/ntsc_reference.cpp native/dsp/pal_reference.cpp native/dsp/picture_filters.cpp
            native/dsp/picture_levels.cpp native/dsp/spectrum.cpp native/dsp/step_grid.cpp native/dsp/sync_levels.cpp
            native/dsp/torn_lines.cpp native/dsp/vert_sync.cpp native/radio/combine.cpp native/radio/antenna_weights.cpp)
target_include_directories(fpvd PRIVATE native native/dsp native/radio)
target_compile_definitions(fpvd PRIVATE kp=kp_fpvd)  # its own namespace: kepyur's decoder has the same names
target_compile_options(fpvd PRIVATE -O3 -ffast-math -Wall)
