#include "xbox360_crypto.h"

#include "binary_io.h"
#include "game_export.h"
#include "xbox360_vinyl.h"

#include <QByteArrayView>
#include <QMessageAuthenticationCode>
#include <QRandomGenerator>
#include <QtEndian>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#include <openssl/evp.h>
#endif

#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>

namespace fls {
namespace {

constexpr int kSha1Size = 20;
constexpr int kSha256Size = 32;
constexpr int kAesBlockSize = 16;
constexpr int kAesKeySize = 16;
constexpr int kProfileIdSize = 8;
constexpr int kSeedSize = 4 + kAesBlockSize;
constexpr int kMaximumAssetSize = 16 * 1024 * 1024;
constexpr int kMotorsport2GuidSize = sizeof(quint32);
constexpr qsizetype kMotorsport2CompressionBlockSize = 96 * 1024;
constexpr QByteArrayView kMotorsport2EncryptedTag("enlv");

struct Envelope {
    QCryptographicHash::Algorithm algorithm;
    int digestSize;
    int macKeySize;
};

constexpr Envelope kSha1 = {QCryptographicHash::Sha1, kSha1Size, 16};
constexpr Envelope kSha256 = {QCryptographicHash::Sha256, kSha256Size, 32};

struct KeyPair {
    QByteArray aes;
    QByteArray mac;
};

struct ProfileKeyOffsets {
    int aes;
    int mac;
};

constexpr ProfileKeyOffsets kMotorsportLiveryOffsets = {5, 1};
constexpr ProfileKeyOffsets kMotorsportGroupOffsets = {2, 7};
constexpr ProfileKeyOffsets kMotorsport2LiveryOffsets = {5, 4};
constexpr ProfileKeyOffsets kHorizonLiveryOffsets = {1, 5};
constexpr ProfileKeyOffsets kHorizonGroupOffsets = {0, 3};

struct KeyLocation {
    ProfileKeyOffsets profileOffsets;
    quint32 aesOffset;
    quint32 macOffset;
};

constexpr KeyLocation kFM4LiveryKeys = {kMotorsportLiveryOffsets, 0xec80, 0xec60};
constexpr KeyLocation kFM4GroupKeys = {kMotorsportGroupOffsets, 0x1d0c4, 0x1d0a4};
constexpr KeyLocation kFH1DiscLiveryKeys = {kHorizonLiveryOffsets, 0xd643, 0x173e4};
constexpr KeyLocation kFH1UpdateLiveryKeys = {kHorizonLiveryOffsets, 0x13a13, 0x1dfe4};

struct BaseKeys {
    QByteArrayView data;
    QByteArrayView mask;
    ProfileKeyOffsets profileOffsets;
};

enum class BundledKeyGame : quint8 { Unknown, Horizon1 = 1, Motorsport2 = 2, Motorsport3 = 3, Motorsport4 = 4 };
enum class BundledKeyKind : quint8 { Livery = 1, Group = 2 };

struct BundledKeyEntry {
    BundledKeyGame game;
    BundledKeyKind kind;
    quint8 aesSize;
    quint8 macSize;
    quint8 aesProfileOffset;
    quint8 macProfileOffset;
};

constexpr char kBundleMagic[] = "X360";
constexpr quint16 kBundleVersion = 1;
constexpr qsizetype kBundleVersionOffset = 4;
constexpr qsizetype kBundleCountOffset = kBundleVersionOffset + sizeof(quint16);
constexpr qsizetype kBundleHeaderSize = kBundleCountOffset + sizeof(quint16);
constexpr qsizetype kBundleEntrySize = 6;
static_assert(sizeof(BundledKeyEntry) == kBundleEntrySize);

const Envelope &envelopeForGame(ExportGameVersion game, Xbox360FileKind kind) {
    if (!xbox360SupportsEncryption(game, kind)) {
        throw std::runtime_error("unsupported Xbox 360 encryption profile");
    }

    return game == ExportGameVersion::Motorsport2 || game == ExportGameVersion::Motorsport3 ? kSha1 : kSha256;
}

BundledKeyGame bundledKeyGame(ExportGameVersion game) {
    switch (game) {
    case ExportGameVersion::Motorsport2:
        return BundledKeyGame::Motorsport2;
    case ExportGameVersion::Motorsport3:
        return BundledKeyGame::Motorsport3;
    case ExportGameVersion::Motorsport4:
        return BundledKeyGame::Motorsport4;
    case ExportGameVersion::Horizon1:
        return BundledKeyGame::Horizon1;
    default:
        return BundledKeyGame::Unknown;
    }
}

QByteArrayView bundledKeyResource() {
#ifdef _WIN32
    constexpr int kResourceType = 10;
    constexpr int kResourceId = 61750;
    const HMODULE module = GetModuleHandleW(nullptr);
    const HRSRC resource = FindResourceW(module, MAKEINTRESOURCEW(kResourceId), MAKEINTRESOURCEW(kResourceType));
    if (resource != nullptr) {
        const HGLOBAL loaded = LoadResource(module, resource);
        const auto *data = loaded == nullptr ? nullptr : static_cast<const char *>(LockResource(loaded));
        if (data != nullptr) {
            return {data, static_cast<qsizetype>(SizeofResource(module, resource))};
        }
    }
#endif

    return {};
}

std::optional<BaseKeys> bundledBaseKeys(ExportGameVersion game, Xbox360FileKind kind) {
    const QByteArrayView bundle = bundledKeyResource();
    const auto bundledGame = bundledKeyGame(game);
    const auto bundledKind = kind == Xbox360FileKind::Livery ? BundledKeyKind::Livery : BundledKeyKind::Group;
    if (bundledGame == BundledKeyGame::Unknown || kind == Xbox360FileKind::Unknown
        || bundle.size() < kBundleHeaderSize || !bundle.startsWith(kBundleMagic)
        || qFromLittleEndian<quint16>(bundle.data() + kBundleVersionOffset) != kBundleVersion) {
        return std::nullopt;
    }
    const qsizetype entryCount = qFromLittleEndian<quint16>(bundle.data() + kBundleCountOffset);
    const qsizetype dataOffset = kBundleHeaderSize + entryCount * kBundleEntrySize;
    const qsizetype packedSize = bundle.size() - dataOffset;
    if (packedSize < 0 || packedSize % 2 != 0) {
        return std::nullopt;
    }
    const QByteArrayView data = bundle.sliced(dataOffset);
    const qsizetype maskSize = packedSize / 2;
    std::optional<BaseKeys> result;
    qsizetype offset = 0;
    for (qsizetype index = 0; index < entryCount; ++index) {
        BundledKeyEntry entry;
        std::memcpy(&entry, bundle.data() + kBundleHeaderSize + index * kBundleEntrySize, sizeof(entry));
        const int macSize = entry.game == BundledKeyGame::Motorsport2 || entry.game == BundledKeyGame::Motorsport3
            ? kSha1.macKeySize : kSha256.macKeySize;
        const int keySize = entry.aesSize + entry.macSize;
        if (entry.aesSize != kAesKeySize || entry.macSize != macSize
            || entry.aesProfileOffset >= kProfileIdSize || entry.macProfileOffset >= kProfileIdSize
            || keySize > maskSize - offset) {
            return std::nullopt;
        }
        if (entry.game == bundledGame && entry.kind == bundledKind) {
            if (result) {
                return std::nullopt;
            }
            result = BaseKeys{data.sliced(maskSize + offset, keySize), data.sliced(offset, keySize),
                              {entry.aesProfileOffset, entry.macProfileOffset}};
        }
        offset += keySize;
    }

    return offset == maskSize ? result : std::nullopt;
}

quint32 beWord(const QByteArray &bytes, qsizetype offset) {
    return qFromBigEndian<quint32>(bytes.constData() + offset);
}

quint32 seedLength(const QByteArray &seed) {
    quint32 value = 0;
    for (int offset = 0; offset < kSeedSize; offset += sizeof(quint32)) {
        value ^= beWord(seed, offset);
    }

    return value;
}

quint32 envelopeLength(const QByteArray &bytes, const Envelope &profile) {
    const qsizetype headerSize = profile.digestSize + kSeedSize;
    const qsizetype cipherSize = bytes.size() - headerSize;
    if (cipherSize < kAesBlockSize || cipherSize % kAesBlockSize != 0
        || bytes.size() > kMaximumAssetSize) {
        return 0;
    }
    const quint32 length = seedLength(bytes.mid(profile.digestSize, kSeedSize));

    return length >= 4 && length <= cipherSize && cipherSize - length < kAesBlockSize ? length : 0;
}

QByteArrayView motorsport2EncryptedBlocks(const QByteArray &bytes) {
    QByteArrayView blocks(bytes);
    if (blocks.size() > kMaximumAssetSize
        || detail::inflateXbox360CompressionBlock(blocks, kMotorsport2EncryptedTag.size()) != kMotorsport2EncryptedTag) {
        return {};
    }

    return blocks;
}

QByteArray unwrapMotorsport2Envelope(const QByteArray &bytes) {
    QByteArray envelope;
    QByteArrayView blocks = motorsport2EncryptedBlocks(bytes);
    while (!blocks.isEmpty()) {
        const QByteArray block = detail::inflateXbox360CompressionBlock(blocks, kMaximumAssetSize - envelope.size());
        if (block.isEmpty()) {
            throw std::runtime_error("invalid FM2 encrypted livery compression block");
        }
        envelope.append(block);
    }

    return envelope;
}

QByteArray wrapMotorsport2Envelope(QByteArrayView envelope) {
    QByteArray blocks;
    detail::appendXbox360CompressionBlock(blocks, kMotorsport2EncryptedTag);
    while (!envelope.isEmpty()) {
        const auto size = std::min(envelope.size(), kMotorsport2CompressionBlockSize);
        detail::appendXbox360CompressionBlock(blocks, envelope.first(size));
        envelope = envelope.sliced(size);
    }

    return blocks;
}

const char *magicForKind(Xbox360FileKind kind) {
    switch (kind) {
    case Xbox360FileKind::Livery:
        return detail::kXbox360LiveryMagic;
    case Xbox360FileKind::Group:
        return detail::kXbox360GroupMagic;
    default:
        throw std::runtime_error("unsupported Xbox 360 vinyl file type");
    }
}

QByteArray aesCbc(const QByteArray &data, const QByteArray &key, QByteArray iv, bool encrypt) {
    QByteArray output(data.size(), Qt::Uninitialized);
#ifdef _WIN32
    BCRYPT_ALG_HANDLE algorithmHandle = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithmHandle, BCRYPT_AES_ALGORITHM, nullptr, 0) < 0) {
        throw std::runtime_error("could not open the AES provider");
    }
    const auto closeAlgorithm = [](BCRYPT_ALG_HANDLE handle) { BCryptCloseAlgorithmProvider(handle, 0); };
    const std::unique_ptr<void, decltype(closeAlgorithm)> algorithm(algorithmHandle, closeAlgorithm);
    wchar_t chainMode[] = BCRYPT_CHAIN_MODE_CBC;
    BCRYPT_KEY_HANDLE keyHandle = nullptr;
    if (BCryptSetProperty(algorithm.get(), BCRYPT_CHAINING_MODE, reinterpret_cast<PUCHAR>(chainMode),
                          sizeof(chainMode), 0) < 0
        || BCryptGenerateSymmetricKey(algorithm.get(), &keyHandle, nullptr, 0,
            reinterpret_cast<PUCHAR>(const_cast<char *>(key.constData())), key.size(), 0) < 0) {
        throw std::runtime_error("could not initialize the AES-CBC key");
    }
    const auto destroyKey = [](BCRYPT_KEY_HANDLE handle) { BCryptDestroyKey(handle); };
    const std::unique_ptr<void, decltype(destroyKey)> cipher(keyHandle, destroyKey);
    ULONG written = 0;
    const auto operation = encrypt ? BCryptEncrypt : BCryptDecrypt;
    if (operation(cipher.get(), reinterpret_cast<PUCHAR>(const_cast<char *>(data.constData())),
                  data.size(), nullptr, reinterpret_cast<PUCHAR>(iv.data()), iv.size(),
                  reinterpret_cast<PUCHAR>(output.data()), output.size(), &written, 0) < 0
        || written != output.size()) {
        throw std::runtime_error("Xbox 360 AES-CBC operation failed");
    }
#else
    const std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> cipher(
        EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    int written = 0;
    int tail = 0;
    output.resize(data.size() + kAesBlockSize);
    if (!cipher || EVP_CipherInit_ex(cipher.get(), EVP_aes_128_cbc(), nullptr,
            reinterpret_cast<const unsigned char *>(key.constData()),
            reinterpret_cast<const unsigned char *>(iv.constData()), encrypt) != 1
        || EVP_CIPHER_CTX_set_padding(cipher.get(), 0) != 1
        || EVP_CipherUpdate(cipher.get(), reinterpret_cast<unsigned char *>(output.data()), &written,
            reinterpret_cast<const unsigned char *>(data.constData()), data.size()) != 1
        || EVP_CipherFinal_ex(cipher.get(), reinterpret_cast<unsigned char *>(output.data()) + written, &tail) != 1
        || written + tail != data.size()) {
        throw std::runtime_error("Xbox 360 AES-CBC operation failed");
    }
    output.truncate(written + tail);
#endif

    return output;
}

QByteArray deriveKey(QByteArrayView base, QByteArrayView profileId,
                     int profileOffset, bool horizon, QByteArrayView mask = {}) {
    QByteArray result(base.size(), Qt::Uninitialized);
    for (qsizetype index = 0; index < base.size(); ++index) {
        const quint8 maskByte = mask.isEmpty() ? 0 : static_cast<quint8>(mask[index]);
        const quint8 byte = static_cast<quint8>(base[index]) ^ maskByte
            ^ static_cast<quint8>(profileId[(index + profileOffset) % kProfileIdSize]);
        result[index] = static_cast<char>(byte + (horizon ? 2 * index : 0));
    }

    return result;
}

KeyPair deriveBaseKeys(ExportGameVersion game, Xbox360FileKind kind, const Envelope &profile,
                       const Xbox360Credentials &credentials) {
    const bool horizon = game == ExportGameVersion::Horizon1;
    const bool livery = kind == Xbox360FileKind::Livery;
    ProfileKeyOffsets offsets = livery ? kMotorsportLiveryOffsets : kMotorsportGroupOffsets;
    if (game == ExportGameVersion::Motorsport2) {
        offsets = kMotorsport2LiveryOffsets;
    } else if (horizon) {
        offsets = livery ? kHorizonLiveryOffsets : kHorizonGroupOffsets;
    }
    BaseKeys keys{credentials.keyData, {}, offsets};
    if (credentials.source == Xbox360KeySource::Bundled) {
        const auto bundled = bundledBaseKeys(game, kind);
        if (!bundled) {
            throw std::runtime_error("no bundled Xbox 360 keys for the selected game and asset type");
        }
        keys = *bundled;
    }
    if (credentials.profileId.size() != kProfileIdSize || keys.data.size() != kAesKeySize + profile.macKeySize) {
        throw std::runtime_error("Xbox 360 key derivation requires base AES and HMAC keys and a profile ID");
    }

    return {deriveKey(keys.data.first(kAesKeySize), credentials.profileId, keys.profileOffsets.aes, horizon,
                      keys.mask.left(kAesKeySize)),
            deriveKey(keys.data.sliced(kAesKeySize), credentials.profileId, keys.profileOffsets.mac, horizon,
                      keys.mask.mid(kAesKeySize))};
}

QByteArray readPeSection(const QByteArray &image, quint32 address, int length) {
    constexpr int kPeOffsetField = 0x3c;
    constexpr int kCoffHeaderSize = 24;
    constexpr int kSectionHeaderSize = 40;
    if (!image.startsWith("MZ") || image.size() < kPeOffsetField + 4) {
        return {};
    }
    const quint32 pe = detail::readLeU32(image, kPeOffsetField);
    if (pe > image.size() - kCoffHeaderSize || image.mid(pe, 4) != QByteArray("PE\0\0", 4)) {
        return {};
    }
    const int count = detail::readLeU16(image, pe + 6);
    int header = pe + kCoffHeaderSize + detail::readLeU16(image, pe + 20);
    for (int index = 0; index < count && header <= image.size() - kSectionHeaderSize;
         ++index, header += kSectionHeaderSize) {
        const quint32 rva = detail::readLeU32(image, header + 12);
        const quint32 size = detail::readLeU32(image, header + 16);
        const quint32 fileOffset = detail::readLeU32(image, header + 20);
        if (address >= rva && static_cast<quint64>(address - rva) + length <= size) {
            const quint64 offset = static_cast<quint64>(fileOffset) + address - rva;
            if (offset + length <= image.size()) {
                return image.mid(static_cast<qsizetype>(offset), length);
            }
        }
    }

    return {};
}

KeyPair deriveExecutableKeys(const Xbox360Credentials &credentials, const KeyLocation &location,
                             const Envelope &profile, bool horizon, bool peLayout) {
    const auto readKey = [&credentials, peLayout](quint32 offset, int size) {
        return peLayout ? readPeSection(credentials.keyData, offset, size)
                        : credentials.keyData.mid(offset, size);
    };
    const QByteArray aes = readKey(location.aesOffset, kAesKeySize);
    const QByteArray mac = readKey(location.macOffset, profile.macKeySize);
    if (aes.size() != kAesKeySize || mac.size() != profile.macKeySize) {
        return {};
    }

    return {deriveKey(aes, credentials.profileId, location.profileOffsets.aes, horizon),
            deriveKey(mac, credentials.profileId, location.profileOffsets.mac, horizon)};
}

QList<KeyPair> candidateKeys(ExportGameVersion game, Xbox360FileKind kind,
                            const Xbox360Credentials &credentials, const Envelope &profile, bool encrypt) {
    if (credentials.source == Xbox360KeySource::ProfileKeys) {
        if (credentials.keyData.size() != kAesKeySize + profile.macKeySize) {
            throw std::runtime_error(QStringLiteral("expected a %1-byte Xbox 360 profile key file")
                .arg(kAesKeySize + profile.macKeySize).toStdString());
        }

        return {{credentials.keyData.left(kAesKeySize), credentials.keyData.mid(kAesKeySize)}};
    }
    if (credentials.source == Xbox360KeySource::BaseKeys || credentials.source == Xbox360KeySource::Bundled) {
        return {deriveBaseKeys(game, kind, profile, credentials)};
    }
    if (!xbox360SupportsExecutableKeys(game, kind) || credentials.profileId.size() != kProfileIdSize) {
        throw std::runtime_error("Xbox 360 executable keys require a supported title and profile ID");
    }
    const bool horizon = game == ExportGameVersion::Horizon1;
    const bool titleUpdate = credentials.source == Xbox360KeySource::HorizonTitleUpdate;
    const KeyLocation &location = horizon ? (titleUpdate ? kFH1UpdateLiveryKeys : kFH1DiscLiveryKeys)
        : kind == Xbox360FileKind::Livery ? kFM4LiveryKeys : kFM4GroupKeys;
    QList<KeyPair> candidates;
    if (horizon) {
        candidates.append(deriveExecutableKeys(credentials, location, profile, true, true));
    }
    candidates.append(deriveExecutableKeys(credentials, location, profile, horizon, false));
    if (horizon && !encrypt) {
        const KeyLocation &alternate = titleUpdate ? kFH1DiscLiveryKeys : kFH1UpdateLiveryKeys;
        candidates.append(deriveExecutableKeys(credentials, alternate, profile, true, true));
        candidates.append(deriveExecutableKeys(credentials, alternate, profile, true, false));
    }
    candidates.removeIf([](const KeyPair &key) { return key.aes.isEmpty(); });
    if (candidates.isEmpty()) {
        throw std::runtime_error("the selected executable does not contain the Xbox 360 key locations");
    }

    return candidates;
}

bool matchesDigest(const QByteArray &expected, const QByteArray &actual) {
    quint8 difference = 0;
    for (qsizetype index = 0; index < expected.size(); ++index) {
        difference |= static_cast<quint8>(expected[index] ^ actual[index]);
    }

    return difference == 0;
}

} // namespace

Xbox360FileKind xbox360FileKind(const QString &fileName) {
    if (fileName.endsWith(QStringLiteral(".liv"), Qt::CaseInsensitive)) {
        return Xbox360FileKind::Livery;
    }
    if (fileName.endsWith(QStringLiteral(".lvg"), Qt::CaseInsensitive)
        || fileName.endsWith(QStringLiteral(".livgroup"), Qt::CaseInsensitive)) {
        return Xbox360FileKind::Group;
    }

    return Xbox360FileKind::Unknown;
}

Xbox360Envelope xbox360Envelope(const QByteArray &bytes) {
    if (detail::isMotorsport2LiveryContainer(bytes) || detail::isMotorsport2Livery(bytes)) {
        return Xbox360Envelope::Motorsport2;
    }
    if (!motorsport2EncryptedBlocks(bytes).isEmpty()) {
        return Xbox360Envelope::Motorsport2Encrypted;
    }
    if (envelopeLength(bytes, kSha256)) {
        return Xbox360Envelope::Sha256;
    }
    if (envelopeLength(bytes, kSha1)) {
        return Xbox360Envelope::Sha1;
    }

    return Xbox360Envelope::Unknown;
}

Xbox360KeyRequirements xbox360KeyRequirements(ExportGameVersion game, Xbox360FileKind kind) {
    return {kProfileIdSize, kAesKeySize, envelopeForGame(game, kind).macKeySize, bundledBaseKeys(game, kind).has_value()};
}

QByteArray xbox360ProfileId(const QString &hex) {
    const QByteArray digits = hex.trimmed().toLatin1();
    const QByteArray profile = QByteArray::fromHex(digits);
    if (digits.size() != kProfileIdSize * 2 || profile.toHex().compare(digits, Qt::CaseInsensitive) != 0) {
        throw std::runtime_error("the Xbox 360 profile ID must contain 16 hexadecimal digits");
    }

    return profile;
}

bool xbox360SupportsEncryption(ExportGameVersion game, Xbox360FileKind kind) {
    return isXbox360ExportGame(game) && kind != Xbox360FileKind::Unknown
        && (game != ExportGameVersion::Motorsport2 || kind == Xbox360FileKind::Livery);
}

bool xbox360SupportsExecutableKeys(ExportGameVersion game, Xbox360FileKind kind) {
    return game == ExportGameVersion::Motorsport4
        || (game == ExportGameVersion::Horizon1 && kind == Xbox360FileKind::Livery);
}

QByteArray decryptXbox360Asset(const QByteArray &bytes, ExportGameVersion game,
                              Xbox360FileKind kind, const Xbox360Credentials &credentials,
                              std::optional<quint32> *motorsport2LiveryGuid) {
    const Envelope &profile = envelopeForGame(game, kind);
    const bool motorsport2 = game == ExportGameVersion::Motorsport2;
    const QByteArray envelope = motorsport2 ? unwrapMotorsport2Envelope(bytes) : bytes;
    const quint32 length = envelopeLength(envelope, profile);

    if (length == 0 || (motorsport2 && length <= kMotorsport2GuidSize)) {
        throw std::runtime_error("invalid Xbox 360 encrypted file length");
    }
    const QByteArray digest = envelope.left(profile.digestSize);
    const QByteArray authenticated = envelope.mid(profile.digestSize);
    for (const KeyPair &keys : candidateKeys(game, kind, credentials, profile, false)) {
        const QByteArray computed = QMessageAuthenticationCode::hash(authenticated, keys.mac, profile.algorithm);
        if (!matchesDigest(digest, computed)) {
            continue;
        }
        QByteArray plain = aesCbc(authenticated.mid(kSeedSize), keys.aes,
                                  authenticated.mid(4, kAesBlockSize), false);
        plain.truncate(length);
        if (motorsport2) {
            const QByteArray payload = detail::inflateMotorsport2Livery(plain.sliced(kMotorsport2GuidSize));
            if (motorsport2LiveryGuid != nullptr) {
                *motorsport2LiveryGuid = beWord(plain, 0);
            }

            return payload;
        }
        if (plain.startsWith(magicForKind(kind))) {
            if (motorsport2LiveryGuid != nullptr) {
                motorsport2LiveryGuid->reset();
            }

            return plain;
        }
    }

    throw std::runtime_error("Xbox 360 file authentication failed for the selected game and keys");
}

QByteArray encryptXbox360Asset(const QByteArray &plain, ExportGameVersion game,
                              Xbox360FileKind kind, const Xbox360Credentials &credentials,
                              std::optional<quint32> motorsport2LiveryGuid) {
    const Envelope &profile = envelopeForGame(game, kind);
    const KeyPair keys = candidateKeys(game, kind, credentials, profile, true).front();
    QByteArray iv;
    QByteArray seed;
    QByteArray padded;
    const bool motorsport2 = game == ExportGameVersion::Motorsport2;
    auto *random = QRandomGenerator::system();

    if (motorsport2) {
        const quint32 guid = motorsport2LiveryGuid ? *motorsport2LiveryGuid
            : random->bounded(std::numeric_limits<quint32>::max()) + 1;
        detail::appendBeU32(padded, guid);
        padded.append(detail::deflateMotorsport2Livery(plain));
    } else {
        if (!plain.startsWith(magicForKind(kind))) {
            throw std::runtime_error("invalid Xbox 360 vinyl payload for encryption");
        }
        padded = plain;
    }
    if (padded.size() > kMaximumAssetSize - 2 * kSeedSize - profile.digestSize) {
        throw std::runtime_error("invalid Xbox 360 vinyl payload for encryption");
    }
    quint32 lengthWord = static_cast<quint32>(padded.size());
    for (int offset = 0; offset < kAesBlockSize; offset += sizeof(quint32)) {
        const quint32 value = random->generate();
        detail::appendBeU32(iv, value);
        lengthWord ^= value;
    }
    detail::appendBeU32(seed, lengthWord);
    seed.append(iv);
    const int paddingSize = (kAesBlockSize - padded.size() % kAesBlockSize) % kAesBlockSize;
    if (motorsport2) {
        for (int index = 0; index < paddingSize; ++index) {
            padded.append(static_cast<char>(random->generate() & 0xff));
        }
    } else {
        const char paddingByte = game == ExportGameVersion::Motorsport4 ? '\xbb' : '\0';
        padded.append(QByteArray(paddingSize, paddingByte));
    }
    seed.append(aesCbc(padded, keys.aes, iv, true));
    const QByteArray envelope = QMessageAuthenticationCode::hash(seed, keys.mac, profile.algorithm) + seed;

    return motorsport2 ? wrapMotorsport2Envelope(envelope) : envelope;
}

} // namespace fls
