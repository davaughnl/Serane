#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>

#include <algorithm>
#include <cmath>

#include "axtui/image.hpp"

namespace axtui {

Bitmap load_image(const std::string& path, int max_side) {
  Bitmap out;
  max_side = std::clamp(max_side, 1, 8192);
  CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, reinterpret_cast<const UInt8*>(path.data()),
                                                         static_cast<CFIndex>(path.size()), false);
  if (!url) return out;
  CGImageSourceRef source = CGImageSourceCreateWithURL(url, nullptr);
  CFRelease(url);
  if (!source) return out;
  CFNumberRef side = CFNumberCreate(nullptr, kCFNumberIntType, &max_side);
  const void* keys[] = {kCGImageSourceCreateThumbnailFromImageAlways, kCGImageSourceCreateThumbnailWithTransform,
                        kCGImageSourceThumbnailMaxPixelSize};
  const void* values[] = {kCFBooleanTrue, kCFBooleanTrue, side};
  CFDictionaryRef options = CFDictionaryCreate(nullptr, keys, values, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CGImageRef image = CGImageSourceCreateThumbnailAtIndex(source, 0, options);
  CFRelease(options);
  CFRelease(side);
  CFRelease(source);
  if (!image) return out;
  const size_t w = CGImageGetWidth(image), h = CGImageGetHeight(image);
  if (w > 0 && h > 0 && w <= 8192 && h <= 8192) {
    std::vector<uint8_t> px(w * h * 4, 0);
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(px.data(), w, h, 8, w * 4, space,
                                             static_cast<uint32_t>(kCGImageAlphaPremultipliedLast) |
                                                 static_cast<uint32_t>(kCGBitmapByteOrder32Big));
    CGColorSpaceRelease(space);
    if (ctx) {
      CGContextDrawImage(ctx, CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h)), image);
      CGContextRelease(ctx);
      for (size_t i = 0; i < px.size(); i += 4)
        for (int k = 0; k < 3 && px[i + 3]; ++k) px[i + k] = static_cast<uint8_t>(std::min(255, px[i + k] * 255 / px[i + 3]));
      out.w = static_cast<int>(w);
      out.h = static_cast<int>(h);
      out.rgba = std::move(px);
    }
  }
  CGImageRelease(image);
  return out;
}

}  // namespace axtui
