// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/update/UpdatePackage.h"

#include "core/FolderName.h"
#include "core/update/UpdateKey.h"

#include <QByteArrayView>
#include <QDataStream>
#include <QIODevice>
#include <QtEndian>

#include <openssl/evp.h>
#include <openssl/pem.h>

#include <cstring>
#include <memory>
#include <utility>

namespace aam {

namespace {

constexpr std::array<char, 4> kMagic = {'A', 'A', 'M', '1'};
constexpr int kMagicLen = static_cast<int>(kMagic.size());
constexpr int kSigLen = 64;  // Ed25519 signature
constexpr int kSizeLen = 8;  // uint64 uncompressed size
constexpr int kHeaderLen = kMagicLen + kSigLen + kSizeLen; // 76

// Pin the wire format so a package produced by one Qt version unpacks on another.
constexpr QDataStream::Version kStreamVersion = QDataStream::Qt_6_5;

using EvpPkey = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using EvpMdCtx = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;

// Ed25519 verify: `sig` (64 bytes) over `msg` under the raw 32-byte public key.
bool ed25519Verify(const UpdatePackage::PublicKey &publicKey, QByteArrayView sig, QByteArrayView msg)
{
    if (sig.size() != kSigLen)
        return false;
    const EvpPkey pkey(EVP_PKEY_new_raw_public_key(
                     EVP_PKEY_ED25519, nullptr,
                     publicKey.data(), publicKey.size()),
                 &EVP_PKEY_free);
    if (!pkey)
        return false;
    const EvpMdCtx ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!ctx)
        return false;
    // Ed25519 is a one-shot, prehash-free scheme: md = nullptr, use EVP_DigestVerify.
    if (EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, pkey.get()) != 1)
        return false;
    return EVP_DigestVerify(ctx.get(),
                            reinterpret_cast<const unsigned char *>(sig.constData()), kSigLen,
                            reinterpret_cast<const unsigned char *>(msg.constData()),
                            static_cast<size_t>(msg.size())) == 1;
}

// Ed25519 sign `msg` with a PEM-encoded private key. Returns the 64-byte signature.
Result<QByteArray> ed25519Sign(const QByteArray &privateKeyPem, const QByteArray &msg)
{
    const std::unique_ptr<BIO, decltype(&BIO_free)> bio(
        BIO_new_mem_buf(privateKeyPem.constData(), static_cast<int>(privateKeyPem.size())), &BIO_free);
    if (!bio)
        return std::unexpected(Error::io(QStringLiteral("failed to read private key")));
    const EvpPkey pkey(PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr), &EVP_PKEY_free);
    if (!pkey)
        return std::unexpected(Error::parse(QStringLiteral("invalid Ed25519 private key PEM")));

    const EvpMdCtx ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!ctx || EVP_DigestSignInit(ctx.get(), nullptr, nullptr, nullptr, pkey.get()) != 1)
        return std::unexpected(Error::io(QStringLiteral("DigestSignInit failed")));

    size_t sigLen = 0;
    if (EVP_DigestSign(ctx.get(), nullptr, &sigLen,
                       reinterpret_cast<const unsigned char *>(msg.constData()),
                       static_cast<size_t>(msg.size())) != 1)
        return std::unexpected(Error::io(QStringLiteral("DigestSign(size) failed")));
    QByteArray sig(static_cast<int>(sigLen), Qt::Uninitialized);
    if (EVP_DigestSign(ctx.get(), reinterpret_cast<unsigned char *>(sig.data()), &sigLen,
                       reinterpret_cast<const unsigned char *>(msg.constData()),
                       static_cast<size_t>(msg.size())) != 1)
        return std::unexpected(Error::io(QStringLiteral("DigestSign failed")));
    sig.resize(static_cast<int>(sigLen));
    return sig;
}

QByteArray serializePayload(const UpdateContents &c)
{
    QByteArray payload;
    QDataStream s(&payload, QIODevice::WriteOnly);
    s.setVersion(kStreamVersion);
    s << UpdatePackage::kFormatVersion;
    s << c.appVersion;
    s << static_cast<quint32>(c.files.size());
    for (const auto &f : c.files)
        s << f.path << f.data;
    return payload;
}

Result<UpdateContents> parsePayload(const QByteArray &payload)
{
    QDataStream s(payload);
    s.setVersion(kStreamVersion);
    quint32 fmt = 0;
    s >> fmt;
    if (fmt != UpdatePackage::kFormatVersion)
        return std::unexpected(Error::parse(
            QStringLiteral("unsupported package format version %1").arg(fmt)));
    UpdateContents c;
    quint32 count = 0;
    s >> c.appVersion >> count;
    for (quint32 i = 0; i < count; ++i) {
        UpdateFile f;
        s >> f.path >> f.data;
        if (s.status() != QDataStream::Ok)
            return std::unexpected(Error::parse(QStringLiteral("truncated package payload")));
        // Every path is later joined onto the staging and the install directory.
        // The signature says who built the package, not that its paths are sane.
        if (!isSafeRelativePath(f.path))
            return std::unexpected(
                Error::parse(QStringLiteral("unsafe path in package: %1").arg(f.path)));
        c.files.push_back(std::move(f));
    }
    if (s.status() != QDataStream::Ok)
        return std::unexpected(Error::parse(QStringLiteral("truncated package payload")));
    if (!s.atEnd())
        return std::unexpected(Error::parse(QStringLiteral("trailing data in package payload")));
    return c;
}

} // namespace

Result<QByteArray> UpdatePackage::pack(const UpdateContents &contents,
                                                     const QByteArray &privateKeyPem)
{
    const QByteArray payload = serializePayload(contents);
    const QByteArray compressed = qCompress(payload, 9);

    QByteArray sizeField(kSizeLen, Qt::Uninitialized);
    qToLittleEndian<quint64>(static_cast<quint64>(payload.size()),
                             reinterpret_cast<uchar *>(sizeField.data()));

    // The signed message is exactly the bytes that follow the signature in the
    // package: the size field then the compressed payload.
    QByteArray signed_ = sizeField;
    signed_.append(compressed);

    const auto sig = ed25519Sign(privateKeyPem, signed_);
    if (!sig)
        return std::unexpected(sig.error());

    QByteArray pkg;
    pkg.reserve(kHeaderLen + compressed.size());
    pkg.append(kMagic.data(), kMagicLen);
    pkg.append(*sig);
    pkg.append(signed_);
    return pkg;
}

Result<UpdatePackage::Keypair> UpdatePackage::generateKeypair()
{
    const EvpPkey pkey(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"), &EVP_PKEY_free);
    if (!pkey)
        return std::unexpected(Error::io(QStringLiteral("Ed25519 keygen failed")));

    const std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), &BIO_free);
    if (!bio || PEM_write_bio_PrivateKey(bio.get(), pkey.get(), nullptr, nullptr, 0, nullptr,
                                         nullptr) != 1)
        return std::unexpected(Error::io(QStringLiteral("failed to serialise private key")));
    char *data = nullptr;
    const long len = BIO_get_mem_data(bio.get(), &data);
    if (!data || len <= 0)
        return std::unexpected(Error::io(QStringLiteral("failed to serialise private key")));

    Keypair pair;
    pair.privatePem = QByteArray(data, static_cast<qsizetype>(len));
    size_t rawLen = kPublicKeyLen;
    if (EVP_PKEY_get_raw_public_key(
            pkey.get(), pair.publicKey.data(), &rawLen) != 1
        || rawLen != kPublicKeyLen)
        return std::unexpected(Error::io(QStringLiteral("failed to extract raw public key")));
    return pair;
}

Result<UpdateContents> UpdatePackage::verifyAndUnpack(const QByteArray &package)
{
    return verifyAndUnpack(package, kUpdatePublicKey);
}

Result<UpdateContents> UpdatePackage::verifyAndUnpack(const QByteArray &package,
                                                                    const PublicKey &publicKey)
{
    if (package.size() < kHeaderLen)
        return std::unexpected(Error::parse(QStringLiteral("package too small")));
    if (package.size() > kMaxPackageBytes)
        return std::unexpected(Error::parse(QStringLiteral("package too large")));
    if (!QByteArrayView(package).startsWith(QByteArrayView(kMagic.data(), kMagicLen)))
        return std::unexpected(Error::parse(QStringLiteral("bad package magic")));

    // Views into the package: nothing here needs a copy of a blob that can be
    // hundreds of megabytes.
    const QByteArrayView whole(package);
    const QByteArrayView sig = whole.sliced(kMagicLen, kSigLen);
    const QByteArrayView signed_ = whole.sliced(kHeaderLen - kSizeLen); // size field + compressed

    // Verify the signature over the still-compressed bytes BEFORE touching them.
    if (!ed25519Verify(publicKey, sig, signed_))
        return std::unexpected(Error::integrity(
            QStringLiteral("update package signature verification failed")));

    const auto origSize = qFromLittleEndian<quint64>(
        reinterpret_cast<const uchar *>(package.constData() + (kHeaderLen - kSizeLen)));
    if (origSize == 0 || std::cmp_greater(origSize, kMaxUncompressed))
        return std::unexpected(Error::parse(QStringLiteral("implausible payload size")));

    const QByteArrayView compressed = whole.sliced(kHeaderLen);
    const QByteArray payload = qUncompress(reinterpret_cast<const uchar *>(compressed.data()),
                                           compressed.size());
    if (payload.isEmpty() || std::cmp_not_equal(payload.size(), origSize))
        return std::unexpected(Error::parse(QStringLiteral("package decompression failed")));

    return parsePayload(payload);
}

} // namespace aam
