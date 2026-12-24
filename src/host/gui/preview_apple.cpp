#include "preview.hpp"
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <system_error>

namespace nl::gui {
    namespace {
        // Takes ownership of the source. Output is premultiplied RGBA, like the WIC decoder.
        Preview decode(CGImageSourceRef source) {
            Preview preview;
            if (!source) return preview;
            CGImageRef image = CGImageSourceCreateImageAtIndex(source, 0, nullptr);
            CFRelease(source);
            if (!image) return preview;
            const auto width = CGImageGetWidth(image), height = CGImageGetHeight(image);
            if (width && height && width <= 2048 && height <= 2048) {
                preview.rgba.resize(width * height * 4);
                CGColorSpaceRef space   = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
                CGContextRef    context = CGBitmapContextCreate(
                    preview.rgba.data(),
                    width,
                    height,
                    8,
                    width * 4,
                    space,
                    static_cast<uint32_t>(kCGImageAlphaPremultipliedLast)
                        | static_cast<uint32_t>(kCGBitmapByteOrder32Big)
                );
                if (context) {
                    CGContextDrawImage(context, CGRectMake(0, 0, width, height), image);
                    CGContextRelease(context);
                    preview.width  = static_cast<int>(width);
                    preview.height = static_cast<int>(height);
                } else preview.rgba.clear();
                CGColorSpaceRelease(space);
            }
            CGImageRelease(image);
            return preview;
        }
    } // namespace

    Preview decodePreview(const std::filesystem::path& path) {
        std::error_code ec;
        if (std::filesystem::file_size(path, ec) > 16 * 1024 * 1024 || ec) return {};
        const auto& name = path.native();
        CFURLRef    url  = CFURLCreateFromFileSystemRepresentation(
            nullptr,
            reinterpret_cast<const UInt8*>(name.data()),
            static_cast<CFIndex>(name.size()),
            false
        );
        if (!url) return {};
        CGImageSourceRef source = CGImageSourceCreateWithURL(url, nullptr);
        CFRelease(url);
        return decode(source);
    }

    Preview decodeIcons(std::string_view png) {
        CFDataRef data = CFDataCreate(
            nullptr,
            reinterpret_cast<const UInt8*>(png.data()),
            static_cast<CFIndex>(png.size())
        );
        if (!data) return {};
        CGImageSourceRef source = CGImageSourceCreateWithData(data, nullptr);
        CFRelease(data);
        return decode(source);
    }
} // namespace nl::gui
