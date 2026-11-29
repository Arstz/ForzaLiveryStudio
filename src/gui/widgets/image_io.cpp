#include "image_io.h"
#include "visual_container.h"

#include <QtCore>
#include <QtGui>
#include <QtSvg/QSvgRenderer>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <objbase.h>
#include <wincodec.h>
#endif

namespace gui {
namespace {

QImage renderSvg(const QByteArray &bytes, QString *error) {
    QSvgRenderer renderer(bytes);
    if (!renderer.isValid()) {
        if (error != nullptr) {
            *error = QStringLiteral("Could not decode SVG image");
        }
        return {};
    }

    QSize size = renderer.defaultSize();
    if (size.isEmpty()) {
        const QSizeF viewBoxSize = renderer.viewBoxF().size();
        size = viewBoxSize.toSize();
    }
    if (size.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("SVG image has no usable size or viewBox");
        }
        return {};
    }

    // Match the memory guard used implicitly by QImage's signed dimensions and
    // reject malicious or accidental documents before allocating their canvas.
    constexpr qint64 kMaxSvgPixels = 64LL * 1024LL * 1024LL;
    if (static_cast<qint64>(size.width()) * size.height() > kMaxSvgPixels) {
        if (error != nullptr) {
            *error = QStringLiteral("SVG canvas is too large (%1 x %2)")
                         .arg(size.width())
                         .arg(size.height());
        }
        return {};
    }

    QImage image(size, QImage::Format_ARGB32_Premultiplied);
    if (image.isNull()) {
        if (error != nullptr) {
            *error = QStringLiteral("Could not allocate the SVG image canvas");
        }
        return {};
    }
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    renderer.render(&painter, QRectF(QPointF(), QSizeF(size)));
    painter.end();
    return image;
}

QString supportedImageFormatsText() {
    QStringList formats;
    for (const QByteArray &format : QImageReader::supportedImageFormats()) {
        formats.push_back(QString::fromLatin1(format));
    }
    formats.sort();
    return formats.join(QStringLiteral(", "));
}

#ifdef Q_OS_WIN
template <typename T>
void releaseCom(T *object) {
    if (object != nullptr) {
        object->Release();
    }
}

QImage readImageWithWic(const QString &path, QString *error) {
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninitialize = SUCCEEDED(init);
    if (FAILED(init) && init != RPC_E_CHANGED_MODE) {
        if (error != nullptr) {
            *error = QStringLiteral("could not initialize Windows image decoder");
        }
        return {};
    }

    IWICImagingFactory *factory = nullptr;
    IWICBitmapDecoder *decoder = nullptr;
    IWICBitmapFrameDecode *frame = nullptr;
    IWICFormatConverter *converter = nullptr;
    QImage image;

    const std::wstring widePath = path.toStdWString();
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory,
                                  nullptr,
                                  CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) {
        hr = factory->CreateDecoderFromFilename(widePath.c_str(),
                                                nullptr,
                                                GENERIC_READ,
                                                WICDecodeMetadataCacheOnLoad,
                                                &decoder);
    }
    if (SUCCEEDED(hr)) {
        hr = decoder->GetFrame(0, &frame);
    }
    if (SUCCEEDED(hr)) {
        hr = factory->CreateFormatConverter(&converter);
    }
    if (SUCCEEDED(hr)) {
        hr = converter->Initialize(frame,
                                   GUID_WICPixelFormat32bppPBGRA,
                                   WICBitmapDitherTypeNone,
                                   nullptr,
                                   0.0,
                                   WICBitmapPaletteTypeCustom);
    }
    UINT width = 0;
    UINT height = 0;
    if (SUCCEEDED(hr)) {
        hr = converter->GetSize(&width, &height);
    }
    if (SUCCEEDED(hr) && width > 0 && height > 0) {
        image = QImage(static_cast<int>(width), static_cast<int>(height), QImage::Format_ARGB32_Premultiplied);
        hr = converter->CopyPixels(nullptr,
                                   static_cast<UINT>(image.bytesPerLine()),
                                   static_cast<UINT>(image.sizeInBytes()),
                                   image.bits());
        if (FAILED(hr)) {
            image = {};
        }
    }

    releaseCom(converter);
    releaseCom(frame);
    releaseCom(decoder);
    releaseCom(factory);
    if (uninitialize) {
        CoUninitialize();
    }
    if (image.isNull() && error != nullptr) {
        *error = QStringLiteral("Windows could not decode this image");
    }
    return image;
}
#endif

} // namespace

bool isSvgGuideFormat(const QString &format) {
    return format.compare(QStringLiteral("svg"), Qt::CaseInsensitive) == 0
        || format.compare(QStringLiteral("svgz"), Qt::CaseInsensitive) == 0
        || format.compare(QStringLiteral("image/svg+xml"), Qt::CaseInsensitive) == 0;
}

QStringList supportedImageSuffixes() {
    QStringList suffixes;
    for (const QByteArray &format : QImageReader::supportedImageFormats()) {
        const QString suffix = QString::fromLatin1(format).toLower();
        if (!suffixes.contains(suffix)) {
            suffixes.push_back(suffix);
        }
        if (suffix == QStringLiteral("jpg") && !suffixes.contains(QStringLiteral("jpeg"))) {
            suffixes.push_back(QStringLiteral("jpeg"));
        }
    }
#ifdef Q_OS_WIN
    for (const QString &suffix : {
             QStringLiteral("bmp"),
             QStringLiteral("dib"),
             QStringLiteral("gif"),
             QStringLiteral("ico"),
             QStringLiteral("jfif"),
             QStringLiteral("jpe"),
             QStringLiteral("jpeg"),
             QStringLiteral("jpg"),
             QStringLiteral("jxr"),
             QStringLiteral("png"),
             QStringLiteral("tif"),
             QStringLiteral("tiff"),
             QStringLiteral("wdp"),
         }) {
        if (!suffixes.contains(suffix)) {
            suffixes.push_back(suffix);
        }
    }
#endif
    if (!suffixes.contains(QStringLiteral("svg"))) {
        suffixes.push_back(QStringLiteral("svg"));
    }
    return suffixes;
}

QString imageDialogFilter() {
    QStringList suffixes = supportedImageSuffixes();
    suffixes.sort();
    QStringList patterns;
    for (const QString &suffix : suffixes) {
        patterns.push_back(QStringLiteral("*.%1").arg(suffix));
    }
    return QStringLiteral("Images (%1);;All files (*)").arg(patterns.join(QLatin1Char(' ')));
}

QImage readGuideImage(const QString &path, QByteArray *format, QString *error) {
    if (QFileInfo(path).suffix().compare(QStringLiteral("svg"), Qt::CaseInsensitive) == 0) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            if (error != nullptr) {
                *error = QStringLiteral("Could not open SVG image: %1").arg(path);
            }
            return {};
        }
        QImage image = renderSvg(file.readAll(), error);
        if (!image.isNull() && format != nullptr) {
            *format = QByteArrayLiteral("svg");
        }
        return image;
    }

    QImageReader reader(path);
    reader.setAutoTransform(true);
    QImage image = reader.read();
    if (!image.isNull()) {
        const QByteArray decodedFormat = reader.format();
        if (format != nullptr) {
            *format = decodedFormat;
        }
        return image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    }

#ifdef Q_OS_WIN
    image = readImageWithWic(path, error);
    if (!image.isNull()) {
        if (format != nullptr) {
            *format = QFileInfo(path).suffix().toLatin1().toLower();
        }
        return image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    }
#endif

    if (error != nullptr && error->isEmpty()) {
        *error = QStringLiteral("Qt cannot decode this image: %1\nSupported Qt formats: %2")
                     .arg(path, supportedImageFormatsText());
    }
    return {};
}

QImage decodeGuideImage(const QByteArray &bytes, const QString &format, QString *error) {
    if (bytes.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("Guide image data is empty");
        }
        return {};
    }
    if (isSvgGuideFormat(format)) {
        return renderSvg(bytes, error);
    }

    QImage image;
    if (!image.loadFromData(bytes, format.toLatin1().constData()) && error != nullptr) {
        *error = QStringLiteral("Could not decode embedded %1 guide image").arg(format);
    }
    return image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
}

QImage decodeGuideImage(const fls::scene::RasterContainer &source, bool imageTopDown) {
    QImage image;
    if (!source.pixels.isEmpty() && source.width > 0 && source.height > 0) {
        image = QImage(reinterpret_cast<const uchar *>(source.pixels.constData()),
                       source.width, source.height, source.width * 4,
                       QImage::Format_ARGB32_Premultiplied).copy();
    } else {
        image = decodeGuideImage(source.encoded, source.format);
    }

    return imageTopDown || image.isNull() ? image : image.mirrored(false, true);
}

QImage readThumbnailImage(const QString &path, QString *error) {
    QImageReader reader(path);
    reader.setAutoTransform(true);
    QImage image = reader.read();
    if (!image.isNull()) {
        return image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    }

#ifdef Q_OS_WIN
    image = readImageWithWic(path, error);
    if (!image.isNull()) {
        return image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    }
#endif

    if (error != nullptr && error->isEmpty()) {
        *error = QStringLiteral("Could not decode thumbnail: %1").arg(path);
    }
    return {};
}

QByteArray encodeGuideImage(const QImage &image, QString *formatOut) {
    if (image.isNull()) {
        return {};
    }
    // Writers receive unpremultiplied ARGB32.
    const QImage source = image.convertToFormat(QImage::Format_ARGB32);

    const auto encode = [&source](const char *format, int quality) -> QByteArray {
        QByteArray bytes;
        QBuffer buffer(&bytes);
        if (!buffer.open(QIODevice::WriteOnly)) {
            return {};
        }
        QImageWriter writer(&buffer, QByteArray(format));
        if (quality >= 0) {
            writer.setQuality(quality);
        }
        if (!writer.write(source)) {
            return {};
        }
        return bytes;
    };

    if (QImageWriter::supportedImageFormats().contains(QByteArrayLiteral("webp"))) {
        const QByteArray webp = encode("webp", 100);
        if (!webp.isEmpty()) {
            if (formatOut != nullptr) {
                *formatOut = QStringLiteral("webp");
            }
            return webp;
        }
    }

    const QByteArray png = encode("png", -1);
    if (!png.isEmpty()) {
        if (formatOut != nullptr) {
            *formatOut = QStringLiteral("png");
        }
        return png;
    }
    return {};
}

} // namespace gui
