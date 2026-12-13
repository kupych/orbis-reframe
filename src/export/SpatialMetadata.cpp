#include "SpatialMetadata.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

namespace exportpipe {

namespace {

// Google Spatial Media V1 UUID: ffcc8263-f855-4a93-8814-587a02521fdd.
constexpr std::array<uint8_t, 16> kSphericalUuid = {
    0xff, 0xcc, 0x82, 0x63, 0xf8, 0x55, 0x4a, 0x93, 0x88, 0x14, 0x58, 0x7a, 0x02, 0x52, 0x1f, 0xdd,
};

constexpr const char kSphericalXml[] =
    "<?xml version=\"1.0\"?><rdf:SphericalVideo\n"
    "xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\"\n"
    "xmlns:GSpherical=\"http://ns.google.com/videos/1.0/spherical/\">"
    "<GSpherical:Spherical>true</GSpherical:Spherical>"
    "<GSpherical:Stitched>true</GSpherical:Stitched>"
    "<GSpherical:StitchingSoftware>orbis-reframe</GSpherical:StitchingSoftware>"
    "<GSpherical:ProjectionType>equirectangular</GSpherical:ProjectionType>"
    "</rdf:SphericalVideo>";

uint32_t readBe32(const uint8_t *p)
{
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

uint64_t readBe64(const uint8_t *p)
{
    return (uint64_t(readBe32(p)) << 32) | uint64_t(readBe32(p + 4));
}

void writeBe32(uint8_t *p, uint32_t v)
{
    p[0] = uint8_t((v >> 24) & 0xFFu);
    p[1] = uint8_t((v >> 16) & 0xFFu);
    p[2] = uint8_t((v >> 8) & 0xFFu);
    p[3] = uint8_t(v & 0xFFu);
}

void writeBe64(uint8_t *p, uint64_t v)
{
    writeBe32(p, uint32_t(v >> 32));
    writeBe32(p + 4, uint32_t(v & 0xFFFFFFFFu));
}

struct Box {
    uint64_t offset = 0; // start of header
    uint64_t size = 0;   // total bytes (header + payload)
    uint32_t header = 8; // 8 or 16
    char type[4] = {};

    bool is(const char (&t)[5]) const { return std::memcmp(type, t, 4) == 0; }
    uint64_t bodyOffset() const { return offset + header; }
    uint64_t end() const { return offset + size; }
};

// Parse one ISO BMFF box header from a buffer covering [pos, limit).
bool parseBox(const uint8_t *buf, uint64_t pos, uint64_t limit, Box &out)
{
    if (pos + 8 > limit)
        return false;
    uint64_t sz = readBe32(buf + pos);
    uint32_t hdr = 8;
    std::memcpy(out.type, buf + pos + 4, 4);
    if (sz == 1) {
        if (pos + 16 > limit)
            return false;
        sz = readBe64(buf + pos + 8);
        hdr = 16;
    } else if (sz == 0) {
        sz = limit - pos;
    }
    if (sz < hdr || pos + sz > limit)
        return false;
    out.offset = pos;
    out.size = sz;
    out.header = hdr;
    return true;
}

// Parse one top-level box header from an open stream.
bool readTopBox(std::istream &in, uint64_t pos, uint64_t fileSize, Box &out)
{
    if (pos + 8 > fileSize)
        return false;
    uint8_t hdrBuf[16] = {};
    in.seekg(static_cast<std::streamoff>(pos));
    if (!in.read(reinterpret_cast<char *>(hdrBuf), 8))
        return false;
    uint64_t sz = readBe32(hdrBuf);
    uint32_t hdr = 8;
    std::memcpy(out.type, hdrBuf + 4, 4);
    if (sz == 1) {
        if (pos + 16 > fileSize || !in.read(reinterpret_cast<char *>(hdrBuf + 8), 8))
            return false;
        sz = readBe64(hdrBuf + 8);
        hdr = 16;
    } else if (sz == 0) {
        sz = fileSize - pos;
    }
    if (sz < hdr || pos + sz > fileSize)
        return false;
    out.offset = pos;
    out.size = sz;
    out.header = hdr;
    return true;
}

// True if `trak` has a child `mdia` -> `hdlr` with handler_type == "vide".
bool isVideoTrack(const uint8_t *moov, const Box &trak)
{
    uint64_t pos = trak.bodyOffset();
    while (pos < trak.end()) {
        Box child;
        if (!parseBox(moov, pos, trak.end(), child))
            return false;
        if (child.is("mdia")) {
            uint64_t mpos = child.bodyOffset();
            while (mpos < child.end()) {
                Box mc;
                if (!parseBox(moov, mpos, child.end(), mc))
                    return false;
                if (mc.is("hdlr")) {
                    // FullBox (4 bytes) + pre_defined (4 bytes) + handler_type (4 bytes).
                    const uint64_t htype = mc.bodyOffset() + 8;
                    if (htype + 4 <= mc.end() && std::memcmp(moov + htype, "vide", 4) == 0)
                        return true;
                }
                mpos = mc.end();
            }
        }
        pos = child.end();
    }
    return false;
}

// Shift every chunk offset inside `stco` / `co64` boxes under [start, end) by
// `delta` (needed only when `moov` sits before `mdat`).
bool shiftChunkOffsets(uint8_t *buf, uint64_t start, uint64_t end, uint64_t delta, std::string &err)
{
    uint64_t pos = start;
    while (pos < end) {
        Box b;
        if (!parseBox(buf, pos, end, b))
            return true;
        if (b.is("trak") || b.is("mdia") || b.is("minf") || b.is("stbl")) {
            if (!shiftChunkOffsets(buf, b.bodyOffset(), b.end(), delta, err))
                return false;
        } else if (b.is("stco")) {
            if (b.bodyOffset() + 8 <= b.end()) {
                const uint32_t count = readBe32(buf + b.bodyOffset() + 4);
                const uint64_t table = b.bodyOffset() + 8;
                if (table + uint64_t(count) * 4 <= b.end()) {
                    for (uint32_t i = 0; i < count; ++i) {
                        uint8_t *entry = buf + table + uint64_t(i) * 4;
                        const uint64_t val = uint64_t(readBe32(entry)) + delta;
                        if (val > std::numeric_limits<uint32_t>::max()) {
                            err = "chunk offset overflow in stco while writing spherical metadata";
                            return false;
                        }
                        writeBe32(entry, uint32_t(val));
                    }
                }
            }
        } else if (b.is("co64")) {
            if (b.bodyOffset() + 8 <= b.end()) {
                const uint32_t count = readBe32(buf + b.bodyOffset() + 4);
                const uint64_t table = b.bodyOffset() + 8;
                if (table + uint64_t(count) * 8 <= b.end()) {
                    for (uint32_t i = 0; i < count; ++i) {
                        uint8_t *entry = buf + table + uint64_t(i) * 8;
                        writeBe64(entry, readBe64(entry) + delta);
                    }
                }
            }
        }
        pos = b.end();
    }
    return true;
}

std::vector<uint8_t> buildSphericalUuidBox()
{
    const size_t xmlLen = std::strlen(kSphericalXml);
    const uint32_t totalSize = static_cast<uint32_t>(8 + kSphericalUuid.size() + xmlLen);
    std::vector<uint8_t> box(totalSize);
    writeBe32(box.data(), totalSize);
    std::memcpy(box.data() + 4, "uuid", 4);
    std::memcpy(box.data() + 8, kSphericalUuid.data(), kSphericalUuid.size());
    std::memcpy(box.data() + 8 + kSphericalUuid.size(), kSphericalXml, xmlLen);
    return box;
}

void writeBoxSize(uint8_t *boxHeader, uint32_t headerSize, uint64_t newSize)
{
    if (headerSize == 16)
        writeBe64(boxHeader + 8, newSize);
    else
        writeBe32(boxHeader, static_cast<uint32_t>(newSize));
}

} // namespace

bool injectSphericalV1(const std::string &mp4Path, std::string &err)
{
    std::error_code ec;
    const uint64_t fileSize = std::filesystem::file_size(mp4Path, ec);
    if (ec || fileSize < 16) {
        err = "cannot read MP4 size for spherical metadata: " + mp4Path;
        return false;
    }

    Box moov;
    bool foundMoov = false;
    bool mdatAfterMoov = false;
    {
        std::ifstream in(mp4Path, std::ios::binary);
        if (!in) {
            err = "cannot open MP4 for spherical metadata: " + mp4Path;
            return false;
        }
        uint64_t pos = 0;
        while (pos < fileSize) {
            Box b;
            if (!readTopBox(in, pos, fileSize, b)) {
                err = "malformed MP4 box layout while injecting spherical metadata";
                return false;
            }
            if (b.is("moov")) {
                moov = b;
                foundMoov = true;
            } else if (b.is("mdat") && foundMoov) {
                mdatAfterMoov = true;
            }
            pos = b.end();
        }
    }
    if (!foundMoov) {
        err = "no moov box in MP4 while injecting spherical metadata";
        return false;
    }

    std::vector<uint8_t> moovBuf(static_cast<size_t>(moov.size));
    {
        std::ifstream in(mp4Path, std::ios::binary);
        in.seekg(static_cast<std::streamoff>(moov.offset));
        if (!in.read(reinterpret_cast<char *>(moovBuf.data()),
                     static_cast<std::streamsize>(moov.size))) {
            err = "failed reading moov box for spherical metadata";
            return false;
        }
    }

    // Locate the first video `trak` inside `moov` and insert the `uuid` box at
    // its end.
    Box moovLocal;
    if (!parseBox(moovBuf.data(), 0, moovBuf.size(), moovLocal)) {
        err = "failed parsing moov box for spherical metadata";
        return false;
    }

    Box videoTrak;
    bool foundVideo = false;
    uint64_t pos = moovLocal.bodyOffset();
    while (pos < moovLocal.end()) {
        Box child;
        if (!parseBox(moovBuf.data(), pos, moovLocal.end(), child))
            break;
        if (child.is("trak") && isVideoTrack(moovBuf.data(), child)) {
            videoTrak = child;
            foundVideo = true;
            break;
        }
        pos = child.end();
    }
    if (!foundVideo) {
        err = "no video track in MP4 while injecting spherical metadata";
        return false;
    }

    const std::vector<uint8_t> uuidBox = buildSphericalUuidBox();
    const uint64_t delta = uuidBox.size();
    if (moovLocal.header == 8 && moovLocal.size + delta > std::numeric_limits<uint32_t>::max()) {
        err = "moov box exceeds 32-bit size limit";
        return false;
    }
    if (videoTrak.header == 8 && videoTrak.size + delta > std::numeric_limits<uint32_t>::max()) {
        err = "trak box exceeds 32-bit size limit";
        return false;
    }

    std::vector<uint8_t> newMoov;
    newMoov.reserve(moovBuf.size() + uuidBox.size());
    newMoov.insert(newMoov.end(), moovBuf.begin(),
                   moovBuf.begin() + static_cast<std::ptrdiff_t>(videoTrak.end()));
    newMoov.insert(newMoov.end(), uuidBox.begin(), uuidBox.end());
    newMoov.insert(newMoov.end(), moovBuf.begin() + static_cast<std::ptrdiff_t>(videoTrak.end()),
                   moovBuf.end());

    writeBoxSize(newMoov.data() + videoTrak.offset, videoTrak.header, videoTrak.size + delta);
    writeBoxSize(newMoov.data(), moovLocal.header, moovLocal.size + delta);

    if (mdatAfterMoov) {
        if (!shiftChunkOffsets(newMoov.data(), moovLocal.header, newMoov.size(), delta, err))
            return false;
    }

    // Fast path: moov is at the very end of the file (FFmpeg's default MP4
    // layout), so overwrite from moov.offset in place without touching mdat.
    if (moov.end() == fileSize) {
        std::fstream io(mp4Path, std::ios::binary | std::ios::in | std::ios::out);
        if (!io) {
            err = "cannot open MP4 for writing spherical metadata: " + mp4Path;
            return false;
        }
        io.seekp(static_cast<std::streamoff>(moov.offset));
        io.write(reinterpret_cast<const char *>(newMoov.data()),
                 static_cast<std::streamsize>(newMoov.size()));
        io.flush();
        if (!io) {
            err = "failed writing spherical metadata into MP4: " + mp4Path;
            return false;
        }
        return true;
    }

    // Fallback when moov precedes other boxes (e.g. faststart): rewrite via a
    // sibling temporary file and replace atomically.
    const std::string tmpPath = mp4Path + ".spatialtmp";
    {
        std::ifstream in(mp4Path, std::ios::binary);
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!in || !out) {
            err = "cannot create temporary file for spherical metadata";
            std::remove(tmpPath.c_str());
            return false;
        }
        std::vector<char> chunk(1 << 20);
        auto copyBytes = [&](uint64_t count) -> bool {
            uint64_t left = count;
            while (left > 0) {
                const size_t n = static_cast<size_t>(std::min<uint64_t>(left, chunk.size()));
                if (!in.read(chunk.data(), static_cast<std::streamsize>(n)) ||
                    !out.write(chunk.data(), static_cast<std::streamsize>(n)))
                    return false;
                left -= n;
            }
            return true;
        };
        if (!copyBytes(moov.offset)) {
            err = "failed copying MP4 prefix for spherical metadata";
            std::remove(tmpPath.c_str());
            return false;
        }
        if (!out.write(reinterpret_cast<const char *>(newMoov.data()),
                       static_cast<std::streamsize>(newMoov.size()))) {
            err = "failed writing updated moov box for spherical metadata";
            std::remove(tmpPath.c_str());
            return false;
        }
        in.seekg(static_cast<std::streamoff>(moov.end()));
        if (!copyBytes(fileSize - moov.end()) || !out.flush()) {
            err = "failed copying MP4 suffix for spherical metadata";
            std::remove(tmpPath.c_str());
            return false;
        }
    }
    std::filesystem::rename(tmpPath, mp4Path, ec);
    if (ec) {
        std::remove(tmpPath.c_str());
        err = "failed replacing MP4 with spherical metadata version: " + ec.message();
        return false;
    }
    return true;
}

} // namespace exportpipe
