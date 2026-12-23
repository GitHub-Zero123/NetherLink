#include "preview.hpp"
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

namespace nl::gui {
    static Preview decode(const std::filesystem::path& path, std::string_view bytes) {
        using Microsoft::WRL::ComPtr;
        std::error_code ec;
        if (bytes.empty() && (std::filesystem::file_size(path, ec) > 16 * 1024 * 1024 || ec)) return {};
        ComPtr<IWICImagingFactory>    factory;
        ComPtr<IWICBitmapDecoder>     decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter>   converter;
        UINT                          width = 0, height = 0;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
            return {};
        ComPtr<IWICStream> stream;
        if (!bytes.empty()) {
            if (FAILED(factory->CreateStream(&stream))
                || FAILED(stream->InitializeFromMemory(
                    reinterpret_cast<BYTE*>(const_cast<char*>(bytes.data())),
                    static_cast<DWORD>(bytes.size())
                ))
                || FAILED(
                    factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)
                ))
                return {};
        } else if (
            FAILED(factory->CreateDecoderFromFilename(
                path.c_str(),
                nullptr,
                GENERIC_READ,
                WICDecodeMetadataCacheOnDemand,
                &decoder
            ))
        )
            return {};
        if (FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&width, &height)) || !width || !height
            || width > 2048 || height > 2048 || FAILED(factory->CreateFormatConverter(&converter))
            || FAILED(converter->Initialize(
                frame.Get(),
                GUID_WICPixelFormat32bppPRGBA,
                WICBitmapDitherTypeNone,
                nullptr,
                0,
                WICBitmapPaletteTypeCustom
            )))
            return {};
        Preview preview;
        preview.width  = int(width);
        preview.height = int(height);
        preview.rgba.resize(width * height * 4);
        if (FAILED(converter->CopyPixels(nullptr, width * 4, width * height * 4, preview.rgba.data()))) return {};
        return preview;
    }
    Preview decodePreview(const std::filesystem::path& path) { return decode(path, {}); }
    Preview decodeIcons(std::string_view png) { return decode({}, png); }
} // namespace nl::gui
