// H264File on macOS: AVFoundation's asset writer with Apple's H.264 encoder (the media engine in Apple silicon,
// so recording costs the CPU almost nothing). Fragmented MP4 like the Windows version: what was written survives a
// crash and the file can be read while it grows. Pictures go in as BGRX (the decoder's frames). Built with ARC.
#include "h264_file.h"

#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>

#include <cstring>
#include <filesystem>

namespace arx {

struct H264File::Impl {
  AVAssetWriter *writer = nil;
  AVAssetWriterInput *input = nil;
  AVAssetWriterInputPixelBufferAdaptor *adaptor = nil;
};

bool H264File::startup() { return true; }  // nothing to start on macOS
void H264File::shutdown() {}

H264File::~H264File() { close(); }

bool H264File::open(const std::wstring &path, const Format &f) {
  close();
  _f = f;
  _last_t = -1;
  _frames = 0;
  _err.clear();
  @autoreleasepool {
    const auto u8 = std::filesystem::path(path).u8string();
    NSString *p = [[NSString alloc] initWithBytes:u8.data() length:u8.size() encoding:NSUTF8StringEncoding];
    NSURL *url = [NSURL fileURLWithPath:p];
    [[NSFileManager defaultManager] removeItemAtURL:url error:nil];  // the writer refuses an existing file
    NSError *e = nil;
    AVAssetWriter *w = [[AVAssetWriter alloc] initWithURL:url fileType:AVFileTypeMPEG4 error:&e];
    if (!w) {
      _err = std::string("creating the file: ") + (e ? e.localizedDescription.UTF8String : "unknown error");
      return false;
    }
    w.movieFragmentInterval = CMTimeMake(2, 1);  // a fragment every 2 s: readable while recording, safe on a crash
    const double fps = static_cast<double>(f.fps_num) / f.fps_den;
    NSDictionary *compression = @{
      AVVideoAverageBitRateKey : @(f.bitrate),
      AVVideoExpectedSourceFrameRateKey : @(fps),
      AVVideoMaxKeyFrameIntervalKey : @(static_cast<int>(fps * 2 + 0.5)),  // a key frame every 2 s (scrubbing)
      AVVideoProfileLevelKey : AVVideoProfileLevelH264HighAutoLevel,
      AVVideoAllowFrameReorderingKey : @NO,  // no B-frames: lower latency, simpler seeking
    };
    NSDictionary *settings = @{
      AVVideoCodecKey : AVVideoCodecTypeH264,
      AVVideoWidthKey : @(f.width),
      AVVideoHeightKey : @(f.height),
      AVVideoCompressionPropertiesKey : compression,
      AVVideoPixelAspectRatioKey : @{
        AVVideoPixelAspectRatioHorizontalSpacingKey : @(f.par_num),
        AVVideoPixelAspectRatioVerticalSpacingKey : @(f.par_den),
      },
    };
    AVAssetWriterInput *in = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:settings];
    in.expectsMediaDataInRealTime = YES;
    NSDictionary *pb = @{
      (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
      (__bridge NSString *)kCVPixelBufferWidthKey : @(f.width),
      (__bridge NSString *)kCVPixelBufferHeightKey : @(f.height),
    };
    AVAssetWriterInputPixelBufferAdaptor *ad = [AVAssetWriterInputPixelBufferAdaptor
        assetWriterInputPixelBufferAdaptorWithAssetWriterInput:in sourcePixelBufferAttributes:pb];
    if (![w canAddInput:in]) {
      _err = "the H.264 encoder refused the format";
      return false;
    }
    [w addInput:in];
    if (![w startWriting]) {
      _err = std::string("starting the file: ") + (w.error ? w.error.localizedDescription.UTF8String : "unknown error");
      return false;
    }
    [w startSessionAtSourceTime:kCMTimeZero];
    _m = new Impl;
    _m->writer = w;
    _m->input = in;
    _m->adaptor = ad;
  }
  return true;
}

bool H264File::write(const uint8_t *bgrx, int64_t t_100ns) {
  if (!_m) return false;
  if (t_100ns <= _last_t) return true;  // times must increase: a repeat is dropped
  @autoreleasepool {
    if (_m->writer.status == AVAssetWriterStatusFailed) {
      _err = std::string("writing: ") + (_m->writer.error ? _m->writer.error.localizedDescription.UTF8String : "failed");
      return false;
    }
    if (!_m->input.readyForMoreMediaData) return true;  // the encoder is behind: skip this picture, never block the feed
    CVPixelBufferRef px = nullptr;
    if (!_m->adaptor.pixelBufferPool ||
        CVPixelBufferPoolCreatePixelBuffer(nullptr, _m->adaptor.pixelBufferPool, &px) != kCVReturnSuccess || !px)
      return true;
    CVPixelBufferLockBaseAddress(px, 0);
    uint8_t *dst = static_cast<uint8_t *>(CVPixelBufferGetBaseAddress(px));
    const size_t stride = CVPixelBufferGetBytesPerRow(px), row = static_cast<size_t>(_f.width) * 4;
    for (int y = 0; y < _f.height; y++) std::memcpy(dst + y * stride, bgrx + y * row, row);
    CVPixelBufferUnlockBaseAddress(px, 0);
    const BOOL ok = [_m->adaptor appendPixelBuffer:px withPresentationTime:CMTimeMake(t_100ns, 10000000)];
    CVPixelBufferRelease(px);
    if (!ok) {
      _err = std::string("writing: ") + (_m->writer.error ? _m->writer.error.localizedDescription.UTF8String : "failed");
      return false;
    }
    _last_t = t_100ns;
    _frames++;
  }
  return true;
}

void H264File::close() {
  if (!_m) return;
  @autoreleasepool {
    if (_m->writer.status == AVAssetWriterStatusWriting) {
      [_m->input markAsFinished];
      if (_last_t >= 0) [_m->writer endSessionAtSourceTime:CMTimeMake(_last_t, 10000000)];
      dispatch_semaphore_t done = dispatch_semaphore_create(0);
      [_m->writer finishWritingWithCompletionHandler:^{
        dispatch_semaphore_signal(done);
      }];
      dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
    } else {
      [_m->writer cancelWriting];
    }
  }
  delete _m;
  _m = nullptr;
}

}  // namespace arx
