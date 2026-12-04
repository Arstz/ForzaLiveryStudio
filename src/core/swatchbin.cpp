#include "swatchbin.h"

#include "binary_io.h"

#include <QByteArrayView>
#include <QFile>
#include <QtEndian>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <utility>

#ifdef Q_OS_WIN
#  include <d3d11.h>
#  include <d3dcompiler.h>
#  include <wrl/client.h>
#endif

namespace fls {

using fls::detail::readLeU16;
using fls::detail::readLeU32;

namespace {

constexpr quint32 kBundleMagic = 0x47727562;   // "Grub" (on disk "burG")
constexpr quint32 kTagTXCB = 0x54584342;       // "TXCB" (on disk "BCXT") texture blob
constexpr quint32 kTagTXCH = 0x54584348;       // "TXCH" (on disk "HCXT") content header

constexpr int kBlobInfoSize = 0x18;
constexpr int kMetadataInfoSize = 0x08;

struct TextureSurface {
    int width = 0;
    int height = 0;
    int formatEncoded = -1;
    int mipCount = 1;
    QByteArray pixels;
};

enum class Encoding : int {
    Bc1 = 0, Bc2 = 1, Bc3 = 2, UnsignedBc4 = 3, SignedBc4 = 4,
    UnsignedBc5 = 5, SignedBc5 = 6, UnsignedBc6H = 7, SignedBc6H = 8,
    Bc7 = 9, R32G32B32A32Float = 10, R16G16B16A16 = 11, R16G16B16A16Float = 12,
    R8G8B8A8 = 13, B5G6R5 = 14, B5G5R5A1 = 15, Dct = 16, IntegerDct = 17,
    Procedural = 18, R8 = 19, A8 = 20, R8G8 = 21, Bc7HighQuality = 22,
};

void setError(QString *error, const QString &message) {
    if (error != nullptr) {
        *error = message;
    }
}

enum class ChannelRange { Unsigned, SignedIntensity, SignedDirection };

void decodeBc4Block(const uint8_t *block, uint8_t out[16], ChannelRange range = ChannelRange::Unsigned) {
    constexpr float kSignedMax = 127.0f;
    constexpr float kByteMax = 255.0f;
    const bool signedEndpoints = range != ChannelRange::Unsigned;
    const auto endpoint = [signedEndpoints](uint8_t value) -> float {
        if (!signedEndpoints || value < 128) return value;

        return (std::max)(-static_cast<int>(kSignedMax), static_cast<int>(value) - 256);
    };
    const float r0 = endpoint(block[0]);
    const float r1 = endpoint(block[1]);
    std::array<float, 8> red;
    red[0] = r0;
    red[1] = r1;
    if (r0 > r1) {
        for (int i = 1; i < 7; ++i) {
            red[i + 1] = ((7 - i) * r0 + i * r1) / 7;
        }
    } else {
        for (int i = 1; i < 5; ++i) {
            red[i + 1] = ((5 - i) * r0 + i * r1) / 5;
        }
        red[6] = signedEndpoints ? -kSignedMax : 0.0f;
        red[7] = signedEndpoints ? kSignedMax : kByteMax;
    }

    // 48 bits of indices in block[2..7], 3 bits per texel.
    uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) {
        bits |= static_cast<uint64_t>(block[2 + i]) << (8 * i);
    }
    for (int i = 0; i < 16; ++i) {
        const int idx = static_cast<int>((bits >> (3 * i)) & 0x7);
        const float value = red[idx];
        if (range == ChannelRange::SignedDirection) {
            out[i] = static_cast<uint8_t>(std::lround((value / kSignedMax * 0.5f + 0.5f) * kByteMax));
        } else if (range == ChannelRange::SignedIntensity) {
            out[i] = static_cast<uint8_t>(std::lround((std::max)(0.0f, value) * kByteMax / kSignedMax));
        } else {
            out[i] = static_cast<uint8_t>(value);
        }
    }
}

constexpr int kBcTileExtent = 4;
constexpr int kRgbaChannels = 4;

template<int Channels, typename DecodeBlock>
void decodeBcTiles(const QByteArray &data, int width, int height, int blockBytes,
                   std::vector<uint8_t> &pixels, DecodeBlock decodeBlock) {
    const auto *source = reinterpret_cast<const uint8_t *>(data.constData());
    const int blocksWide = (width + kBcTileExtent - 1) / kBcTileExtent;
    const int blocksHigh = (height + kBcTileExtent - 1) / kBcTileExtent;

    for (int blockY = 0; blockY < blocksHigh; ++blockY) {
        for (int blockX = 0; blockX < blocksWide; ++blockX) {
            std::array<uint8_t, kBcTileExtent * kBcTileExtent * Channels> tile;
            const int column = blockX * kBcTileExtent;
            const int row = blockY * kBcTileExtent;
            const int columns = std::min<int>(kBcTileExtent, width - column);
            const int rows = std::min<int>(kBcTileExtent, height - row);

            decodeBlock(source, tile.data());
            source += blockBytes;
            for (int tileRow = 0; tileRow < rows; ++tileRow) {
                const size_t destination = (static_cast<size_t>(row + tileRow) * width + column) * Channels;
                std::copy_n(tile.data() + tileRow * kBcTileExtent * Channels,
                            columns * Channels, pixels.begin() + destination);
            }
        }
    }
}

SwatchMask decodeBc4Surface(const QByteArray &data, int width, int height, ChannelRange range, QString *error) {
    const int blocksWide = (width + 3) / 4;
    const int blocksHigh = (height + 3) / 4;
    const qint64 needed = static_cast<qint64>(blocksWide) * blocksHigh * 8;
    if (data.size() < needed) {
        setError(error, QStringLiteral("swatchbin BC4 data truncated"));
        return {};
    }

    SwatchMask mask;
    mask.width = width;
    mask.height = height;
    mask.coverage.assign(static_cast<size_t>(width) * height, 0);

    decodeBcTiles<1>(data, width, height, 8, mask.coverage,
        [range](const uint8_t *source, uint8_t *tile) { decodeBc4Block(source, tile, range); });

    return mask;
}

SwatchMask decodeR8Surface(const QByteArray &data, int width, int height, QString *error) {
    const qint64 needed = static_cast<qint64>(width) * height;
    if (data.size() < needed) {
        setError(error, QStringLiteral("swatchbin R8 data truncated"));
        return {};
    }
    SwatchMask mask;
    mask.width = width;
    mask.height = height;
    mask.coverage.resize(static_cast<size_t>(width) * height);
    std::memcpy(mask.coverage.data(), data.constData(), static_cast<size_t>(needed));
    return mask;
}

SwatchImage decodeRgba8Surface(const QByteArray &data, int width, int height, QString *error) {
    const qint64 needed = static_cast<qint64>(width) * height * 4;
    if (data.size() < needed) {
        setError(error, QStringLiteral("swatchbin RGBA8 data truncated"));
        return {};
    }
    SwatchImage image;
    image.width = width;
    image.height = height;
    image.rgba.resize(static_cast<size_t>(needed));
    std::memcpy(image.rgba.data(), data.constData(), static_cast<size_t>(needed));
    return image;
}

std::array<uint8_t, 4> color565(quint16 value) {
    const int r = (value >> 11) & 0x1f;
    const int g = (value >> 5) & 0x3f;
    const int b = value & 0x1f;
    return {static_cast<uint8_t>((r * 255 + 15) / 31),
            static_cast<uint8_t>((g * 255 + 31) / 63),
            static_cast<uint8_t>((b * 255 + 15) / 31), 255};
}

void decodeBc1Colors(const uint8_t *block, bool opaque, uint8_t out[64]) {
    const quint16 c0 = static_cast<quint16>(block[0] | (block[1] << 8));
    const quint16 c1 = static_cast<quint16>(block[2] | (block[3] << 8));
    std::array<std::array<uint8_t, 4>, 4> colors{};
    colors[0] = color565(c0);
    colors[1] = color565(c1);
    if (c0 > c1 || opaque) {
        for (int channel = 0; channel < 3; ++channel) {
            colors[2][channel] = static_cast<uint8_t>((2 * colors[0][channel] + colors[1][channel]) / 3);
            colors[3][channel] = static_cast<uint8_t>((colors[0][channel] + 2 * colors[1][channel]) / 3);
        }
        colors[2][3] = 255;
        colors[3][3] = 255;
    } else {
        for (int channel = 0; channel < 3; ++channel) {
            colors[2][channel] = static_cast<uint8_t>((colors[0][channel] + colors[1][channel]) / 2);
        }
        colors[2][3] = 255;
        colors[3] = {0, 0, 0, 0};
    }
    const quint32 indices = static_cast<quint32>(block[4])
        | (static_cast<quint32>(block[5]) << 8)
        | (static_cast<quint32>(block[6]) << 16)
        | (static_cast<quint32>(block[7]) << 24);
    for (int pixel = 0; pixel < 16; ++pixel) {
        const auto &color = colors[(indices >> (pixel * 2)) & 3];
        std::copy(color.begin(), color.end(), out + pixel * 4);
    }
}

SwatchImage decodeBcSurface(const QByteArray &data, int width, int height, Encoding encoding, QString *error) {
    const int blockBytes = encoding == Encoding::Bc1 ? 8 : 16;
    const int blocksWide = (width + 3) / 4;
    const int blocksHigh = (height + 3) / 4;
    const qint64 needed = static_cast<qint64>(blocksWide) * blocksHigh * blockBytes;
    if (data.size() < needed) {
        setError(error, QStringLiteral("swatchbin BC data truncated"));
        return {};
    }

    SwatchImage image;
    image.width = width;
    image.height = height;
    image.rgba.assign(static_cast<size_t>(width) * height * 4, 0);
    decodeBcTiles<kRgbaChannels>(data, width, height, blockBytes, image.rgba,
        [encoding](const uint8_t *source, uint8_t *tile) {
            if (encoding == Encoding::Bc1) {
                decodeBc1Colors(source, false, tile);
            } else {
                decodeBc1Colors(source + 8, true, tile);
                if (encoding == Encoding::Bc2) {
                    for (int pixel = 0; pixel < 16; ++pixel) {
                        const int nibble = (source[pixel / 2] >> ((pixel & 1) * 4)) & 0xf;
                        tile[pixel * kRgbaChannels + 3] = static_cast<uint8_t>(nibble * 17);
                    }
                } else {
                    uint8_t alpha[16];
                    decodeBc4Block(source, alpha);
                    for (int pixel = 0; pixel < 16; ++pixel) {
                        tile[pixel * kRgbaChannels + 3] = alpha[pixel];
                    }
                }
            }
        });

    return image;
}

SwatchImage decodeBc5Surface(const QByteArray &data, int width, int height, ChannelRange range, QString *error) {
    const int blocksWide = (width + 3) / 4;
    const int blocksHigh = (height + 3) / 4;
    const qint64 needed = static_cast<qint64>(blocksWide) * blocksHigh * 16;
    if (data.size() < needed) {
        setError(error, QStringLiteral("swatchbin BC5 data truncated"));
        return {};
    }
    SwatchImage image;
    image.width = width;
    image.height = height;
    image.rgba.assign(static_cast<size_t>(width) * height * 4, 255);
    decodeBcTiles<kRgbaChannels>(data, width, height, 16, image.rgba,
        [range](const uint8_t *source, uint8_t *tile) {
            uint8_t red[16];
            uint8_t green[16];
            decodeBc4Block(source, red, range);
            decodeBc4Block(source + 8, green, range);
            for (int pixel = 0; pixel < 16; ++pixel) {
                tile[pixel * kRgbaChannels] = red[pixel];
                tile[pixel * kRgbaChannels + 1] = green[pixel];
                tile[pixel * kRgbaChannels + 2] = 255;
                tile[pixel * kRgbaChannels + 3] = 255;
            }
        });

    return image;
}

SwatchImage decodeChannelSurface(const QByteArray &data, int width, int height, int channels, QString *error) {
    const qint64 needed = static_cast<qint64>(width) * height * channels;
    if (data.size() < needed) {
        setError(error, QStringLiteral("swatchbin channel data truncated"));
        return {};
    }
    SwatchImage image;
    image.width = width;
    image.height = height;
    image.rgba.assign(static_cast<size_t>(width) * height * 4, 255);
    const auto *src = reinterpret_cast<const uint8_t *>(data.constData());
    for (int pixel = 0; pixel < width * height; ++pixel) {
        const size_t dst = static_cast<size_t>(pixel) * 4;
        image.rgba[dst] = src[pixel * channels];
        image.rgba[dst + 1] = channels > 1 ? src[pixel * channels + 1] : src[pixel * channels];
        image.rgba[dst + 2] = channels > 1 ? 0 : src[pixel * channels];
    }
    return image;
}

#ifdef Q_OS_WIN
QString hresultString(const char *step, HRESULT hr) {
    return QStringLiteral("%1 failed (HRESULT 0x%2)")
        .arg(QString::fromLatin1(step))
        .arg(static_cast<quint32>(hr), 8, 16, QLatin1Char('0'));
}

struct Bc7Decoder {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;

    bool initialize(QString *error) {
        using Microsoft::WRL::ComPtr;

        const D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0,
        };
        D3D_FEATURE_LEVEL selectedLevel = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                       levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                                       &device, &selectedLevel, &context);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                                   &device, &selectedLevel, &context);
        }
        if (FAILED(hr)) {
            setError(error, hresultString("D3D11CreateDevice", hr));
            return false;
        }

        static constexpr char kVs[] = R"(
    float4 main(uint id : SV_VertexID) : SV_POSITION {
        float2 pos[3] = { float2(-1.0, -1.0), float2(-1.0, 3.0), float2(3.0, -1.0) };
        return float4(pos[id], 0.0, 1.0);
    }
    )";
        static constexpr char kPs[] = R"(
    Texture2D tex0 : register(t0);
    float4 main(float4 pos : SV_POSITION) : SV_Target {
        return tex0.Load(int3(int2(pos.xy), 0));
    }
    )";

        ComPtr<ID3DBlob> vsBlob;
        ComPtr<ID3DBlob> psBlob;
        ComPtr<ID3DBlob> shaderError;
        hr = D3DCompile(kVs, std::strlen(kVs), nullptr, nullptr, nullptr, "main", "vs_4_0",
                        0, 0, &vsBlob, &shaderError);
        if (FAILED(hr)) {
            setError(error, hresultString("D3DCompile(VS)", hr));
            return false;
        }
        hr = D3DCompile(kPs, std::strlen(kPs), nullptr, nullptr, nullptr, "main", "ps_4_0",
                        0, 0, &psBlob, &shaderError);
        if (FAILED(hr)) {
            setError(error, hresultString("D3DCompile(PS)", hr));
            return false;
        }

        hr = device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs);
        if (FAILED(hr)) {
            setError(error, hresultString("CreateVertexShader", hr));
            return false;
        }
        hr = device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps);
        if (FAILED(hr)) {
            setError(error, hresultString("CreatePixelShader", hr));
            return false;
        }

        return true;
    }
};

SwatchImage decodeBc7Surface(const QByteArray &data, int width, int height, QString *error) {
    constexpr int kBlockExtent = 4;
    const int blocksWide = (width - 1) / kBlockExtent + 1;
    const int blocksHigh = (height - 1) / kBlockExtent + 1;
    const qint64 needed = static_cast<qint64>(blocksWide) * blocksHigh * 16;
    if (data.size() < needed) {
        setError(error, QStringLiteral("swatchbin BC7 data truncated"));
        return {};
    }

    using Microsoft::WRL::ComPtr;
    static std::mutex decoderMutex;
    static std::unique_ptr<Bc7Decoder> decoder;
    const std::lock_guard lock(decoderMutex);
    if (!decoder) {
        auto initialized = std::make_unique<Bc7Decoder>();
        if (!initialized->initialize(error)) {
            return {};
        }
        decoder = std::move(initialized);
    }
    const auto &device = decoder->device;
    const auto &context = decoder->context;
    const auto &vs = decoder->vs;
    const auto &ps = decoder->ps;
    HRESULT hr = S_OK;

    D3D11_TEXTURE2D_DESC srcDesc{};
    srcDesc.Width = static_cast<UINT>(blocksWide) * kBlockExtent;
    srcDesc.Height = static_cast<UINT>(blocksHigh) * kBlockExtent;
    srcDesc.MipLevels = 1;
    srcDesc.ArraySize = 1;
    srcDesc.Format = DXGI_FORMAT_BC7_UNORM;
    srcDesc.SampleDesc.Count = 1;
    srcDesc.Usage = D3D11_USAGE_IMMUTABLE;
    srcDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA srcData{};
    srcData.pSysMem = data.constData();
    srcData.SysMemPitch = static_cast<UINT>(blocksWide * 16);
    srcData.SysMemSlicePitch = static_cast<UINT>(needed);
    ComPtr<ID3D11Texture2D> srcTexture;
    hr = device->CreateTexture2D(&srcDesc, &srcData, &srcTexture);
    if (FAILED(hr)) {
        setError(error, hresultString("CreateTexture2D(BC7)", hr));
        return {};
    }

    ComPtr<ID3D11ShaderResourceView> srv;
    hr = device->CreateShaderResourceView(srcTexture.Get(), nullptr, &srv);
    if (FAILED(hr)) {
        setError(error, hresultString("CreateShaderResourceView", hr));
        return {};
    }

    D3D11_TEXTURE2D_DESC dstDesc{};
    dstDesc.Width = static_cast<UINT>(width);
    dstDesc.Height = static_cast<UINT>(height);
    dstDesc.MipLevels = 1;
    dstDesc.ArraySize = 1;
    dstDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dstDesc.SampleDesc.Count = 1;
    dstDesc.Usage = D3D11_USAGE_DEFAULT;
    dstDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> renderTexture;
    hr = device->CreateTexture2D(&dstDesc, nullptr, &renderTexture);
    if (FAILED(hr)) {
        setError(error, hresultString("CreateTexture2D(RGBA)", hr));
        return {};
    }

    ComPtr<ID3D11RenderTargetView> rtv;
    hr = device->CreateRenderTargetView(renderTexture.Get(), nullptr, &rtv);
    if (FAILED(hr)) {
        setError(error, hresultString("CreateRenderTargetView", hr));
        return {};
    }

    const float clear[4] = {0, 0, 0, 0};
    context->ClearRenderTargetView(rtv.Get(), clear);
    ID3D11RenderTargetView *rtvs[] = {rtv.Get()};
    context->OMSetRenderTargets(1, rtvs, nullptr);
    D3D11_VIEWPORT viewport{};
    viewport.Width = static_cast<float>(width);
    viewport.Height = static_cast<float>(height);
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;
    context->RSSetViewports(1, &viewport);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vs.Get(), nullptr, 0);
    context->PSSetShader(ps.Get(), nullptr, 0);
    ID3D11ShaderResourceView *srvs[] = {srv.Get()};
    context->PSSetShaderResources(0, 1, srvs);
    context->Draw(3, 0);
    context->ClearState();

    D3D11_TEXTURE2D_DESC stagingDesc = dstDesc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> stagingTexture;
    hr = device->CreateTexture2D(&stagingDesc, nullptr, &stagingTexture);
    if (FAILED(hr)) {
        setError(error, hresultString("CreateTexture2D(staging)", hr));
        return {};
    }
    context->CopyResource(stagingTexture.Get(), renderTexture.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = context->Map(stagingTexture.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        setError(error, hresultString("Map(staging)", hr));
        return {};
    }

    SwatchImage image;
    image.width = width;
    image.height = height;
    image.rgba.resize(static_cast<size_t>(width) * height * 4);
    auto *dst = image.rgba.data();
    const auto *src = static_cast<const uint8_t *>(mapped.pData);
    const size_t rowBytes = static_cast<size_t>(width) * 4;
    for (int y = 0; y < height; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * rowBytes,
                    src + static_cast<size_t>(y) * mapped.RowPitch,
                    rowBytes);
    }
    context->Unmap(stagingTexture.Get(), 0);
    return image;
}
#else
SwatchImage decodeBc7Surface(const QByteArray &, int, int, QString *error) {
    setError(error, QStringLiteral("BC7 swatchbin decode is only supported on Windows"));
    return {};
}
#endif

constexpr int kDurangoBlobVersion = 2;
constexpr int kDurangoHeaderSize = 35;
constexpr int kDurangoThin1D = 13;
constexpr int kDurangoThin2D = 14;
constexpr int kDurangoPitchAlignment = 256;

struct DurangoTile {
    std::array<int, 8> columnBits;
    std::array<int, 8> rowBits;
    int width;
    int height;
};

constexpr DurangoTile kDurangoMicroTile = {{1, 4, 16}, {2, 8, 32}, 8, 8};
constexpr std::array kDurangoMacroTiles = {
    DurangoTile{{1, 4, 16, 256, 768, 1024, 2048, 4096}, {2, 8, 32, 320, 640, 4096, 2048, 3072}, 128, 64},
    DurangoTile{{1, 4, 16, 128, 384, 512, 1024, 2048}, {2, 8, 32, 192, 2304, 1024, 1536}, 64, 64},
    DurangoTile{{1, 4, 16, 64, 192, 256, 512, 1024}, {2, 8, 32, 1088, 640, 768}, 64, 32},
    DurangoTile{{1, 4, 16, 32, 96, 128, 256, 512}, {2, 8, 1024, 544, 320, 384}, 64, 32},
    DurangoTile{{1, 4, 512, 16, 48, 64, 128, 256}, {2, 8, 1024, 272, 160, 192}, 64, 32},
};

struct DurangoElement {
    int bytes;
    int extent;
};

std::optional<DurangoElement> durangoElement(Encoding format) {
    switch (format) {
    case Encoding::R8:
    case Encoding::A8:
        return DurangoElement{1, 1};
    case Encoding::R8G8:
        return DurangoElement{2, 1};
    case Encoding::R8G8B8A8:
        return DurangoElement{4, 1};
    case Encoding::Bc1:
    case Encoding::UnsignedBc4:
    case Encoding::SignedBc4:
        return DurangoElement{8, kBcTileExtent};
    case Encoding::Bc2:
    case Encoding::Bc3:
    case Encoding::UnsignedBc5:
    case Encoding::SignedBc5:
    case Encoding::Bc7:
    case Encoding::Bc7HighQuality:
        return DurangoElement{16, kBcTileExtent};
    default:
        return std::nullopt;
    }
}

int addressBits(int coordinate, const std::array<int, 8> &masks) {
    int result = 0;
    for (int mask : masks) {
        if ((coordinate & 1) != 0) {
            result ^= mask;
        }
        coordinate >>= 1;
    }

    return result;
}

int ceilDivide(int value, int divisor) {
    return (value + divisor - 1) / divisor;
}

struct DurangoMip {
    const DurangoTile &tile;
    int columns;
    int rows;
    int pitch;
    int paddedRows;

    qint64 tiledSize(int elementBytes) const {
        return static_cast<qint64>(pitch) * paddedRows * elementBytes;
    }
};

DurangoMip durangoMipLayout(int width, int height, int mipCount, int level, int tileMode,
                            const DurangoElement &element) {
    const auto &macroTile = kDurangoMacroTiles[std::countr_zero(static_cast<unsigned>(element.bytes))];
    const int baseColumns = ceilDivide(width, element.extent);
    const int columns = ceilDivide((std::max)(1, width >> level), element.extent);
    const int rows = ceilDivide((std::max)(1, height >> level), element.extent);
    const int mipColumns = mipCount > 1
        ? (std::max)(1, static_cast<int>(std::bit_ceil(static_cast<unsigned>(baseColumns))) >> level) : columns;
    const int mipRows = mipCount > 1 ? static_cast<int>(std::bit_ceil(static_cast<unsigned>(rows))) : rows;
    const int pitch = tileMode == kDurangoThin2D ? (std::max)(mipColumns, macroTile.width >> level) : mipColumns;
    const bool macroTiled = tileMode == kDurangoThin2D
        && (level == 0 || (pitch >= macroTile.width && mipRows >= macroTile.height));
    const DurangoTile &tile = macroTiled ? macroTile : kDurangoMicroTile;
    const int paddedRows = ceilDivide(mipRows, tile.height) * tile.height;
    const int pitchAlignment = macroTiled ? tile.width : (std::max)(tile.width,
        kDurangoPitchAlignment / std::gcd(kDurangoPitchAlignment, paddedRows * element.bytes));

    return {tile, columns, rows, ceilDivide(pitch, pitchAlignment) * pitchAlignment, paddedRows};
}

QByteArray detileDurangoMip(QByteArrayView data, const DurangoMip &mip, int elementBytes) {
    QByteArray linear(static_cast<qsizetype>(mip.columns) * mip.rows * elementBytes, Qt::Uninitialized);
    std::vector<int> columnOffsets(mip.columns);
    const auto &tile = mip.tile;
    const int tilesWide = mip.pitch / tile.width;
    const int elementsPerTile = tile.width * tile.height;
    char *destination = linear.data();
    for (int column = 0; column < mip.columns; ++column) {
        columnOffsets[column] = addressBits(column, tile.columnBits);
    }
    for (int row = 0; row < mip.rows; ++row) {
        const int tileRow = (row / tile.height) * tilesWide;
        const int rowOffset = addressBits(row, tile.rowBits);
        for (int column = 0; column < mip.columns; ++column) {
            const qsizetype tileIndex = tileRow + column / tile.width;
            const qsizetype element = tileIndex * elementsPerTile + (columnOffsets[column] ^ rowOffset);
            std::memcpy(destination, data.data() + element * elementBytes, elementBytes);
            destination += elementBytes;
        }
    }

    return linear;
}

std::optional<TextureSurface> readDurangoSurface(const QByteArray &bytes, int header,
                                                 QByteArrayView payload, int mipIndex, QString *error) {
    TextureSurface surface;
    const int width = readLeU16(bytes, header + 16);
    const int height = readLeU16(bytes, header + 18);
    const int depth = readLeU16(bytes, header + 20);
    const int tiledWidth = readLeU16(bytes, header + 22);
    const int tiledHeight = readLeU16(bytes, header + 24);
    const int tiledDepth = readLeU16(bytes, header + 26);
    const int mipCount = static_cast<quint8>(bytes[header + 28]);
    const int tiledMipCount = static_cast<quint8>(bytes[header + 29]);
    const int tiledMipOffset = static_cast<quint8>(bytes[header + 30]);
    const quint32 flags = readLeU32(bytes, header + 31);
    const int tileMode = flags & 0x1f;
    const int encoding = (flags >> 5) & 0x3f;
    const int transcoding = (flags >> 11) & 0x3f;
    const int format = transcoding > 1 ? transcoding - 2 : encoding;
    const auto element = durangoElement(static_cast<Encoding>(format));
    constexpr quint32 kCubeOrVolume = (1u << 25) | (1u << 26);
    constexpr int kMaxMipCount = std::numeric_limits<quint16>::digits;

    if (width <= 0 || height <= 0 || depth != 1 || (flags & kCubeOrVolume) != 0
        || tiledWidth != width || tiledHeight != height || tiledDepth != 1
        || mipCount <= 0 || mipCount > kMaxMipCount || tiledMipCount != mipCount || tiledMipOffset != 0) {
        setError(error, QStringLiteral("unsupported Xbox swatchbin dimensions or mip layout"));
        return std::nullopt;
    }
    if (!element || (tileMode != kDurangoThin1D && tileMode != kDurangoThin2D)) {
        setError(error, QStringLiteral("unsupported Xbox swatchbin encoding %1 or tile mode %2").arg(format).arg(tileMode));
        return std::nullopt;
    }
    if (mipIndex < 0 || mipIndex >= mipCount) {
        setError(error, QStringLiteral("swatchbin mip level unavailable"));
        return std::nullopt;
    }
    qint64 offset = 0;
    for (int level = 0; level < mipIndex; ++level) {
        offset += durangoMipLayout(width, height, mipCount, level, tileMode, *element).tiledSize(element->bytes);
    }
    const auto mip = durangoMipLayout(width, height, mipCount, mipIndex, tileMode, *element);
    const qint64 size = mip.tiledSize(element->bytes);
    if (offset + size > payload.size()) {
        setError(error, QStringLiteral("Xbox swatchbin tiled data truncated"));
        return std::nullopt;
    }
    surface.pixels = detileDurangoMip(payload.sliced(offset, size), mip, element->bytes);
    surface.width = (std::max)(1, width >> mipIndex);
    surface.height = (std::max)(1, height >> mipIndex);
    surface.formatEncoded = format;
    surface.mipCount = mipCount;

    return surface;
}

std::optional<TextureSurface> readTextureSurface(const QByteArray &bytes, QString *error, int mipIndex = 0) {
    if (bytes.size() < 8 || readLeU32(bytes, 0) != kBundleMagic) {
        setError(error, QStringLiteral("not a Grub bundle (bad magic)"));
        return std::nullopt;
    }
    if (bytes.size() > (std::numeric_limits<int>::max)()) {
        setError(error, QStringLiteral("swatchbin bundle exceeds supported size"));
        return std::nullopt;
    }

    const quint8 verMajor = static_cast<quint8>(bytes[4]);
    const quint8 verMinor = static_cast<quint8>(bytes[5]);

    int pos = 6;
    quint32 blobCount = 0;
    if (verMajor > 1 || (verMajor == 1 && verMinor >= 1)) {
        if (bytes.size() < 20) {
            setError(error, QStringLiteral("swatchbin bundle header truncated"));
            return std::nullopt;
        }
        pos += 2 + 4 + 4; // int16 padding, u32 headerSize, u32 totalSize
        blobCount = readLeU32(bytes, pos);
        pos += 4;
    } else {
        blobCount = readLeU16(bytes, pos);
        pos += 2 + 8;
    }

    const int blobHeadersStart = pos;
    for (quint32 i = 0; i < blobCount; ++i) {
        const qint64 header = blobHeadersStart + static_cast<qint64>(i) * kBlobInfoSize;
        if (header + kBlobInfoSize > bytes.size()) {
            break;
        }
        if (readLeU32(bytes, header) != kTagTXCB) {
            continue;
        }

        const quint16 metadataCount = readLeU16(bytes, header + 6);
        const quint32 metadataOffset = readLeU32(bytes, header + 8);
        const quint32 dataOffset = readLeU32(bytes, header + 12);
        const quint32 compressedSize = readLeU32(bytes, header + 16);
        const quint32 uncompressedSize = readLeU32(bytes, header + 20);
        const quint32 sizeToRead = uncompressedSize > 0 ? uncompressedSize : compressedSize;

        qint64 txchData = -1;
        int txchSize = 0;
        for (quint32 m = 0; m < metadataCount; ++m) {
            const qint64 recordBase = metadataOffset + static_cast<qint64>(m) * kMetadataInfoSize;
            if (recordBase + kMetadataInfoSize > bytes.size()) {
                break;
            }
            if (readLeU32(bytes, recordBase) == kTagTXCH) {
                txchData = recordBase + readLeU16(bytes, recordBase + 6);
                txchSize = readLeU16(bytes, recordBase + 4) >> 4;
                break;
            }
        }
        if (static_cast<qint64>(dataOffset) + sizeToRead > bytes.size()) {
            setError(error, QStringLiteral("swatchbin pixel data out of range"));
            return std::nullopt;
        }
        if (bytes[header + 4] == kDurangoBlobVersion) {
            if (txchData < 0 || txchSize < kDurangoHeaderSize || txchData + txchSize > dataOffset) {
                setError(error, QStringLiteral("swatchbin missing Xbox TXCH header"));
                return std::nullopt;
            }
            return readDurangoSurface(bytes, txchData, QByteArrayView(bytes).sliced(dataOffset, sizeToRead), mipIndex, error);
        }
        if (txchData < 0 || txchData + 64 > bytes.size()) {
            setError(error, QStringLiteral("swatchbin missing TXCH header"));
            return std::nullopt;
        }

        const int width = static_cast<int>(readLeU32(bytes, txchData + 0x18));
        const int height = static_cast<int>(readLeU32(bytes, txchData + 0x1C));
        const quint16 packed = readLeU16(bytes, txchData + 0x24);
        const int platform = packed >> 14;
        const qint32 transcoding = static_cast<qint32>(readLeU32(bytes, txchData + 0x28));
        const quint32 slicesOffset = readLeU32(bytes, txchData + 0x38);
        const int mipCount = static_cast<quint8>(bytes[txchData + 0x26]);

        if (platform != 0) {
            setError(error, QStringLiteral("swatchbin is Xbox/Durango format (tiled); not supported"));
            return std::nullopt;
        }
        if (width <= 0 || height <= 0 || slicesOffset == 0) {
            setError(error, QStringLiteral("swatchbin has no decodable slice"));
            return std::nullopt;
        }

        const qint64 sliceRecord = static_cast<qint64>(txchData) + slicesOffset;
        if (sliceRecord < 0 || sliceRecord + 4 > bytes.size() || mipCount > 32 || mipIndex < 0) {
            setError(error, QStringLiteral("swatchbin slice metadata out of range"));
            return std::nullopt;
        }
        const int sliceEnc = static_cast<int>(readLeU32(bytes, static_cast<int>(sliceRecord)));
        int formatEncoded = sliceEnc;
        if (transcoding > 1) {
            formatEncoded = transcoding - 2;
        }

        TextureSurface surface;
        surface.width = width;
        surface.height = height;
        surface.formatEncoded = formatEncoded;
        surface.pixels = bytes.mid(static_cast<int>(dataOffset), static_cast<int>(sizeToRead));
        if (mipCount > 0 && sliceRecord + 12 <= bytes.size()) {
            const quint32 descriptorsOffset = readLeU32(bytes, static_cast<int>(sliceRecord) + 4);
            const qint64 descriptor = static_cast<qint64>(txchData) + descriptorsOffset + static_cast<qint64>(mipIndex) * 12;
            if (descriptorsOffset == 0 || mipIndex >= mipCount || descriptor < 0 || descriptor + 12 > bytes.size()) {
                setError(error, QStringLiteral("swatchbin mip descriptor out of range"));
                return std::nullopt;
            }
            const quint32 byteLength = readLeU32(bytes, static_cast<int>(descriptor));
            const quint32 byteOffset = readLeU32(bytes, static_cast<int>(descriptor) + 4);
            if (static_cast<quint64>(byteOffset) + byteLength > sizeToRead) {
                setError(error, QStringLiteral("swatchbin mip payload out of range"));
                return std::nullopt;
            }
            surface.mipCount = mipCount;
            surface.pixels = surface.pixels.mid(byteOffset, byteLength);
            for (int level = 0; level < mipIndex; ++level) {
                surface.width = (std::max)(1, surface.width / 2);
                surface.height = (std::max)(1, surface.height / 2);
            }
        } else if (mipIndex != 0) {
            setError(error, QStringLiteral("swatchbin mip level unavailable"));
            return std::nullopt;
        }
        return surface;
    }

    setError(error, QStringLiteral("no TXCB texture blob found in swatchbin"));
    return std::nullopt;
}

SwatchImage decodeSurfaceImage(const TextureSurface *surface, QString *error) {
    switch (static_cast<Encoding>(surface->formatEncoded)) {
    case Encoding::Bc1:
    case Encoding::Bc2:
    case Encoding::Bc3:
        return decodeBcSurface(surface->pixels, surface->width, surface->height,
                               static_cast<Encoding>(surface->formatEncoded), error);
    case Encoding::UnsignedBc4:
    case Encoding::SignedBc4: {
        const ChannelRange range = surface->formatEncoded == static_cast<int>(Encoding::SignedBc4)
            ? ChannelRange::SignedIntensity : ChannelRange::Unsigned;
        const SwatchMask mask = decodeBc4Surface(surface->pixels, surface->width, surface->height, range, error);
        if (!mask.valid()) return {};
        SwatchImage image;
        image.width = mask.width;
        image.height = mask.height;
        image.rgba.resize(mask.coverage.size() * kRgbaChannels);
        for (size_t pixel = 0; pixel < mask.coverage.size(); ++pixel) {
            std::fill_n(image.rgba.begin() + pixel * kRgbaChannels, 3, mask.coverage[pixel]);
            image.rgba[pixel * kRgbaChannels + 3] = 255;
        }

        return image;
    }
    case Encoding::UnsignedBc5:
        return decodeBc5Surface(surface->pixels, surface->width, surface->height, ChannelRange::Unsigned, error);
    case Encoding::SignedBc5:
        return decodeBc5Surface(surface->pixels, surface->width, surface->height, ChannelRange::SignedDirection, error);
    case Encoding::Bc7:
    case Encoding::Bc7HighQuality:
        return decodeBc7Surface(surface->pixels, surface->width, surface->height, error);
    case Encoding::R8G8B8A8:
        return decodeRgba8Surface(surface->pixels, surface->width, surface->height, error);
    case Encoding::R8:
    case Encoding::A8:
        return decodeChannelSurface(surface->pixels, surface->width, surface->height, 1, error);
    case Encoding::R8G8:
        return decodeChannelSurface(surface->pixels, surface->width, surface->height, 2, error);
    default:
        setError(error, QStringLiteral("swatchbin encoding %1 not supported as a color image")
                            .arg(surface->formatEncoded));
        return {};
    }
}

qsizetype xbox360TileOffset(int x, int y, int pitch, int elementShift) {
    const int macro = ((x >> 5) + (y >> 5) * (pitch >> 5)) << (elementShift + 7);
    const int micro = ((x & 7) + ((y & 6) << 2)) << elementShift;
    const int offset = macro + ((micro & ~15) << 1) + (micro & 15)
        + ((y & 8) << (elementShift + 3)) + ((y & 1) << 4);

    return ((offset & ~511) << 3) + ((offset & 448) << 2) + (offset & 63)
        + ((y & 16) << 7) + ((((y & 8) >> 2) + (x >> 3)) & 3) * 64;
}

} // namespace

SwatchMask decodeSwatchMask(const QByteArray &bytes, QString *error) {
    const auto surface = readTextureSurface(bytes, error);
    if (!surface) return {};
    switch (static_cast<Encoding>(surface->formatEncoded)) {
    case Encoding::UnsignedBc4:
        return decodeBc4Surface(surface->pixels, surface->width, surface->height, ChannelRange::Unsigned, error);
    case Encoding::SignedBc4:
        return decodeBc4Surface(surface->pixels, surface->width, surface->height, ChannelRange::SignedIntensity, error);
    case Encoding::R8:
    case Encoding::A8:
        return decodeR8Surface(surface->pixels, surface->width, surface->height, error);
    default:
        setError(error, QStringLiteral("swatchbin encoding %1 not supported (only BC4/R8 masks)").arg(surface->formatEncoded));
        return {};
    }
}

SwatchImage decodeSwatchImage(const QByteArray &bytes, QString *error) {
    const auto surface = readTextureSurface(bytes, error);

    return surface ? decodeSurfaceImage(&*surface, error) : SwatchImage{};
}

SwatchImage decodeXbox360Texture(const QByteArray &bytes, Xbox360TextureStorage storage) {
    constexpr int kHeaderSize = 52;
    constexpr int kFetchOffset = 28;
    if (bytes.size() < kHeaderSize || qFromBigEndian<quint32>(bytes.constData()) != 3) return {};
    const auto fetchWord = [&bytes](int index) {
        return qFromBigEndian<quint32>(bytes.constData() + kFetchOffset + index * sizeof(quint32));
    };
    TextureSurface surface;
    const quint32 layout = fetchWord(0);
    const quint32 format = fetchWord(1);
    const quint32 dimensions = fetchWord(2);
    const quint32 mipLayout = fetchWord(5);
    const bool useTextureLayout = storage == Xbox360TextureStorage::TextureLayout;
    const bool tiled = useTextureLayout && (layout >> 31) != 0;
    const int endian = (format >> 6) & 3;
    const int pitch = static_cast<int>((layout >> 22) & 511) * 32;
    int blockEdge = 4;
    int elementBytes = 16;
    if (((mipLayout >> 9) & 3) != 1) return {};
    surface.width = (dimensions & 8191) + 1;
    surface.height = ((dimensions >> 13) & 8191) + 1;
    switch (format & 63) {
    case 6:  surface.formatEncoded = int(Encoding::R8G8B8A8); blockEdge = 1; elementBytes = 4; break;
    case 18:
    case 51: surface.formatEncoded = int(Encoding::Bc1); elementBytes = 8; break;
    case 19:
    case 52: surface.formatEncoded = int(Encoding::Bc2); break;
    case 20:
    case 53: surface.formatEncoded = int(Encoding::Bc3); break;
    default: return {};
    }

    const int columns = (surface.width + blockEdge - 1) / blockEdge;
    const int rows = (surface.height + blockEdge - 1) / blockEdge;
    const int blockPitch = useTextureLayout ? (pitch + blockEdge - 1) / blockEdge : columns;
    const int tiledPitch = (blockPitch + 31) & ~31;
    const int elementShift = std::countr_zero(static_cast<unsigned>(elementBytes));
    const qsizetype size = qsizetype(columns) * rows * elementBytes;
    const int logWidth = std::bit_width(static_cast<unsigned>(surface.width - 1));
    const int logHeight = std::bit_width(static_cast<unsigned>(surface.height - 1));
    const bool packed = useTextureLayout && (mipLayout & (1u << 11)) != 0 && (std::min)(logWidth, logHeight) <= 4;
    const int xStart = packed && logWidth <= logHeight ? 16 / blockEdge : 0;
    const int yStart = packed && logWidth > logHeight ? 16 / blockEdge : 0;
    const QByteArrayView payload = QByteArrayView(bytes).sliced(kHeaderSize);
    constexpr std::array<int, 4> kEndianByteMasks = {0, 1, 3, 2};
    if (blockPitch < columns || size > payload.size()) return {};
    surface.pixels.resize(size);
    char *destination = surface.pixels.data();
    for (int y = 0; y < rows; ++y) {
        for (int x = 0; x < columns; ++x) {
            const qsizetype address = tiled
                ? xbox360TileOffset(x + xStart, y + yStart, tiledPitch, elementShift)
                : (qsizetype(y + yStart) * blockPitch + x + xStart) * elementBytes;
            if (address + elementBytes > payload.size()) return {};
            for (int byte = 0; byte < elementBytes; ++byte) {
                *destination++ = payload[address + (byte ^ kEndianByteMasks[endian])];
            }
        }
    }

    return decodeSurfaceImage(&surface, nullptr);
}

std::vector<SwatchImage> decodeSwatchMipImages(const QByteArray &bytes, QString *error) {
    std::vector<SwatchImage> images;
    const auto first = readTextureSurface(bytes, error);

    if (!first) return {};
    images.reserve(first->mipCount);
    for (int level = 0; level < first->mipCount; ++level) {
        const auto surface = level == 0 ? first : readTextureSurface(bytes, error, level);
        if (!surface) return {};
        auto image = decodeSurfaceImage(&*surface, error);
        if (!image.valid()) return {};
        images.push_back(std::move(image));
    }

    return images;
}

SwatchMask loadSwatchMask(const QString &path, QString *error) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        setError(error, QStringLiteral("cannot open %1").arg(path));
        return {};
    }
    return decodeSwatchMask(file.readAll(), error);
}

SwatchImage loadSwatchImage(const QString &path, QString *error) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        setError(error, QStringLiteral("cannot open %1").arg(path));
        return {};
    }
    return decodeSwatchImage(file.readAll(), error);
}

} // namespace fls
