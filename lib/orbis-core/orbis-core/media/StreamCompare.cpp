// SPDX-License-Identifier: MIT OR Apache-2.0
#include <orbis-core/media/StreamCompare.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
}

namespace orbiscore {

namespace {

std::string sizeText(int w, int h) { return std::to_string(w) + "x" + std::to_string(h); }

std::string pixelFormatText(int format)
{
    const char *name = av_get_pix_fmt_name(static_cast<AVPixelFormat>(format));
    return name ? name : "unknown (" + std::to_string(format) + ")";
}

std::string byteText(uint8_t b)
{
    char s[8];
    std::snprintf(s, sizeof(s), "0x%02x", b);
    return s;
}

// --- HEVC hvcC SPS HRD-tolerant comparison ---------------------------------
// Cameras like the Insta360 X5 write a per-chapter HRD bit_rate_value_minus1
// in the SPS VUI HRD parameters, while keeping every decoding parameter
// identical across chapters. Comparing HEVC extradata bit-for-bit outside
// vui_parameters -> hrd_parameters lets decode-compatible chapters open as one
// recording while still rejecting any real coding difference.

struct BitReader {
    const uint8_t *data = nullptr;
    size_t totalBits = 0;
    size_t pos = 0;
    bool error = false;

    uint32_t readBits(int n)
    {
        if (n < 0 || n > 32 || pos + size_t(n) > totalBits) {
            error = true;
            return 0;
        }
        uint32_t v = 0;
        for (int i = 0; i < n; ++i) {
            const uint8_t bit = (data[pos >> 3] >> (7 - (pos & 7))) & 1u;
            v = (v << 1) | bit;
            ++pos;
        }
        return v;
    }

    void skipBits(size_t n)
    {
        if (pos + n > totalBits) {
            error = true;
            pos = totalBits;
            return;
        }
        pos += n;
    }

    uint32_t readUe()
    {
        int zeros = 0;
        while (pos < totalBits && readBits(1) == 0) {
            if (++zeros > 31) {
                error = true;
                return 0;
            }
        }
        if (error)
            return 0;
        const uint32_t tail = zeros > 0 ? readBits(zeros) : 0;
        return ((1u << zeros) - 1u) + tail;
    }

    int32_t readSe()
    {
        const uint32_t u = readUe();
        return (u & 1u) ? int32_t((u + 1u) >> 1) : -int32_t(u >> 1);
    }

    uint8_t bitAt(size_t i) const { return (data[i >> 3] >> (7 - (i & 7))) & 1u; }
};

std::vector<uint8_t> ebspToRbsp(const uint8_t *nal, size_t len)
{
    std::vector<uint8_t> out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        if (i >= 2 && nal[i] == 0x03 && nal[i - 1] == 0x00 && nal[i - 2] == 0x00)
            continue;
        out.push_back(nal[i]);
    }
    return out;
}

// Locate the [hrdStart, hrdEnd) bit range of vui_parameters -> hrd_parameters
// inside an HEVC SPS RBSP (excluding the 2-byte NAL header). Returns false if
// the SPS has no VUI HRD parameters or cannot be parsed cleanly.
bool findHevcSpsHrdRange(const std::vector<uint8_t> &rbsp, size_t &hrdStart, size_t &hrdEnd)
{
    BitReader br{rbsp.data(), rbsp.size() * 8, 0, false};
    br.skipBits(4); // sps_video_parameter_set_id
    const uint32_t maxSubLayersMinus1 = br.readBits(3);
    br.skipBits(1); // sps_temporal_id_nesting_flag
    if (br.error || maxSubLayersMinus1 > 6)
        return false;

    // profile_tier_level(1, maxSubLayersMinus1)
    br.skipBits(96);
    bool subProf[7] = {};
    bool subLevel[7] = {};
    for (uint32_t i = 0; i < maxSubLayersMinus1; ++i) {
        subProf[i] = br.readBits(1) != 0;
        subLevel[i] = br.readBits(1) != 0;
    }
    if (maxSubLayersMinus1 > 0)
        br.skipBits(2 * size_t(8 - maxSubLayersMinus1));
    for (uint32_t i = 0; i < maxSubLayersMinus1; ++i) {
        if (subProf[i])
            br.skipBits(88);
        if (subLevel[i])
            br.skipBits(8);
    }

    br.readUe(); // sps_seq_parameter_set_id
    const uint32_t chroma = br.readUe();
    if (chroma == 3)
        br.skipBits(1); // separate_colour_plane_flag
    br.readUe();        // pic_width_in_luma_samples
    br.readUe();        // pic_height_in_luma_samples
    if (br.readBits(1)) // conformance_window_flag
        for (int i = 0; i < 4; ++i)
            br.readUe();
    br.readUe(); // bit_depth_luma_minus8
    br.readUe(); // bit_depth_chroma_minus8
    const uint32_t log2MaxPocMinus4 = br.readUe();
    if (br.error || log2MaxPocMinus4 > 12)
        return false;

    const bool orderingFlag = br.readBits(1) != 0;
    for (uint32_t i = orderingFlag ? 0 : maxSubLayersMinus1; i <= maxSubLayersMinus1; ++i) {
        br.readUe();
        br.readUe();
        br.readUe();
    }
    for (int i = 0; i < 6; ++i)
        br.readUe();

    if (br.readBits(1)) {     // scaling_list_enabled_flag
        if (br.readBits(1)) { // sps_scaling_list_data_present_flag
            for (int sizeId = 0; sizeId < 4; ++sizeId) {
                const int step = sizeId == 3 ? 3 : 1;
                for (int matrixId = 0; matrixId < 6; matrixId += step) {
                    if (!br.readBits(1)) {
                        br.readUe();
                    } else {
                        const int coefNum = std::min(64, 1 << (4 + (sizeId << 1)));
                        if (sizeId > 1)
                            br.readSe();
                        for (int k = 0; k < coefNum; ++k)
                            br.readSe();
                    }
                }
            }
        }
    }

    br.skipBits(2);     // amp_enabled_flag, sample_adaptive_offset_enabled_flag
    if (br.readBits(1)) // pcm_enabled_flag
    {
        br.skipBits(8); // pcm_sample_bit_depth_luma/chroma_minus1
        br.readUe();
        br.readUe();
        br.skipBits(1); // pcm_loop_filter_disabled_flag
    }

    // short_term_ref_pic_sets
    const uint32_t numStRps = br.readUe();
    if (br.error || numStRps > 64)
        return false;
    std::vector<uint32_t> numDeltaPocs(numStRps, 0);
    for (uint32_t i = 0; i < numStRps; ++i) {
        const bool interPred = i > 0 && br.readBits(1) != 0;
        if (interPred) {
            const uint32_t refIdx = i - 1;
            br.skipBits(1); // delta_rps_sign
            br.readUe();    // abs_delta_rps_minus1
            uint32_t count = 0;
            for (uint32_t j = 0; j <= numDeltaPocs[refIdx]; ++j) {
                const bool used = br.readBits(1) != 0;
                const bool useDelta = used || br.readBits(1) != 0;
                if (useDelta)
                    ++count;
            }
            numDeltaPocs[i] = count;
        } else {
            const uint32_t numNeg = br.readUe();
            const uint32_t numPos = br.readUe();
            if (br.error || numNeg > 16 || numPos > 16)
                return false;
            for (uint32_t j = 0; j < numNeg + numPos; ++j) {
                br.readUe();
                br.skipBits(1);
            }
            numDeltaPocs[i] = numNeg + numPos;
        }
    }

    if (br.readBits(1)) { // long_term_ref_pics_present_flag
        const uint32_t nLt = br.readUe();
        if (br.error || nLt > 32)
            return false;
        for (uint32_t i = 0; i < nLt; ++i) {
            br.skipBits(log2MaxPocMinus4 + 4);
            br.skipBits(1);
        }
    }
    br.skipBits(2); // sps_temporal_mvp_enabled_flag, strong_intra_smoothing_enabled_flag

    if (!br.readBits(1)) // vui_parameters_present_flag
        return false;

    // vui_parameters()
    if (br.readBits(1)) { // aspect_ratio_info_present_flag
        if (br.readBits(8) == 255)
            br.skipBits(32);
    }
    if (br.readBits(1)) // overscan_info_present_flag
        br.skipBits(1);
    if (br.readBits(1)) {   // video_signal_type_present_flag
        br.skipBits(4);     // video_format, video_full_range_flag
        if (br.readBits(1)) // colour_description_present_flag
            br.skipBits(24);
    }
    if (br.readBits(1)) { // chroma_loc_info_present_flag
        br.readUe();
        br.readUe();
    }
    br.skipBits(3);     // neutral_chroma, field_seq, frame_field_info
    if (br.readBits(1)) // default_display_window_flag
        for (int i = 0; i < 4; ++i)
            br.readUe();
    if (!br.readBits(1)) // vui_timing_info_present_flag
        return false;
    br.skipBits(64);    // vui_num_units_in_tick, vui_time_scale
    if (br.readBits(1)) // vui_poc_proportional_to_timing_flag
        br.readUe();
    if (!br.readBits(1)) // vui_hrd_parameters_present_flag
        return false;

    // hrd_parameters(1, maxSubLayersMinus1)
    hrdStart = br.pos;
    const bool nalHrd = br.readBits(1) != 0;
    const bool vclHrd = br.readBits(1) != 0;
    bool subPicHrd = false;
    if (nalHrd || vclHrd) {
        subPicHrd = br.readBits(1) != 0;
        if (subPicHrd)
            br.skipBits(19); // tick_divisor(8), du_cpb_removal(5), sub_pic_cpb(1), dpb_output(5)
        br.skipBits(8);      // bit_rate_scale(4), cpb_size_scale(4)
        if (subPicHrd)
            br.skipBits(4); // cpb_size_du_scale(4)
        br.skipBits(15);    // initial_cpb(5), au_cpb(5), dpb_output(5)
    }
    auto skipSubLayerHrd = [&](uint32_t cpbCnt) {
        for (uint32_t j = 0; j <= cpbCnt; ++j) {
            br.readUe(); // bit_rate_value_minus1
            br.readUe(); // cpb_size_value_minus1
            if (subPicHrd) {
                br.readUe(); // cpb_size_du_value_minus1
                br.readUe(); // bit_rate_du_value_minus1
            }
            br.skipBits(1); // cbr_flag
        }
    };
    for (uint32_t i = 0; i <= maxSubLayersMinus1; ++i) {
        const bool fixedGen = br.readBits(1) != 0;
        const bool fixedCvs = fixedGen || br.readBits(1) != 0;
        bool lowDelay = false;
        if (fixedCvs)
            br.readUe(); // elemental_duration_in_tc_minus1
        else
            lowDelay = br.readBits(1) != 0;
        const uint32_t cpbCnt = lowDelay ? 0 : br.readUe();
        if (br.error || cpbCnt > 31)
            return false;
        if (nalHrd)
            skipSubLayerHrd(cpbCnt);
        if (vclHrd)
            skipSubLayerHrd(cpbCnt);
    }
    hrdEnd = br.pos;
    return !br.error;
}

size_t rbspStopBit(const std::vector<uint8_t> &rbsp)
{
    for (size_t i = rbsp.size() * 8; i > 0; --i) {
        const size_t idx = i - 1;
        if ((rbsp[idx >> 3] >> (7 - (idx & 7))) & 1u)
            return idx;
    }
    return 0;
}

bool hevcSpsEqualIgnoringHrd(const uint8_t *nalA, size_t lenA, const uint8_t *nalB, size_t lenB)
{
    if (lenA < 3 || lenB < 3)
        return false;
    if (nalA[0] != nalB[0] || nalA[1] != nalB[1])
        return false;
    const std::vector<uint8_t> rbspA = ebspToRbsp(nalA + 2, lenA - 2);
    const std::vector<uint8_t> rbspB = ebspToRbsp(nalB + 2, lenB - 2);
    size_t startA = 0, endA = 0, startB = 0, endB = 0;
    if (!findHevcSpsHrdRange(rbspA, startA, endA) || !findHevcSpsHrdRange(rbspB, startB, endB))
        return false;
    if (startA != startB)
        return false;
    const BitReader a{rbspA.data(), rbspA.size() * 8, 0, false};
    const BitReader b{rbspB.data(), rbspB.size() * 8, 0, false};
    for (size_t i = 0; i < startA; ++i)
        if (a.bitAt(i) != b.bitAt(i))
            return false;
    const size_t stopA = rbspStopBit(rbspA);
    const size_t stopB = rbspStopBit(rbspB);
    if (stopA < endA || stopB < endB || (stopA - endA) != (stopB - endB))
        return false;
    for (size_t k = 0; k <= stopA - endA; ++k)
        if (a.bitAt(endA + k) != b.bitAt(endB + k))
            return false;
    return true;
}

uint16_t readBe16(const uint8_t *p) { return uint16_t((uint16_t(p[0]) << 8) | p[1]); }

bool hevcExtradataCompatible(const uint8_t *a, int sizeA, const uint8_t *b, int sizeB)
{
    if (!a || !b || sizeA < 23 || sizeB < 23)
        return false;
    if (a[0] != 1 || b[0] != 1) // hvcC configurationVersion == 1
        return false;
    if (std::memcmp(a, b, 23) != 0)
        return false;
    const int numArrays = a[22];
    int posA = 23, posB = 23;
    for (int arr = 0; arr < numArrays; ++arr) {
        if (posA + 3 > sizeA || posB + 3 > sizeB)
            return false;
        const uint8_t hdrA = a[posA], hdrB = b[posB];
        const uint16_t nA = readBe16(a + posA + 1), nB = readBe16(b + posB + 1);
        if (hdrA != hdrB || nA != nB)
            return false;
        posA += 3;
        posB += 3;
        const uint8_t nalType = hdrA & 0x3Fu;
        for (uint16_t n = 0; n < nA; ++n) {
            if (posA + 2 > sizeA || posB + 2 > sizeB)
                return false;
            const uint16_t lenA = readBe16(a + posA);
            const uint16_t lenB = readBe16(b + posB);
            posA += 2;
            posB += 2;
            if (posA + lenA > sizeA || posB + lenB > sizeB)
                return false;
            const bool exact = lenA == lenB && std::memcmp(a + posA, b + posB, lenA) == 0;
            if (!exact) {
                if (nalType != 33 || !hevcSpsEqualIgnoringHrd(a + posA, lenA, b + posB, lenB))
                    return false;
            }
            posA += lenA;
            posB += lenB;
        }
    }
    return posA == sizeA && posB == sizeB;
}

} // namespace

std::vector<StreamDifference> CompareLensStreams(const AVStream *first, const AVStream *other)
{
    std::vector<StreamDifference> d;
    const AVCodecParameters *a = first->codecpar;
    const AVCodecParameters *b = other->codecpar;
    if (a->codec_id != b->codec_id)
        d.push_back({"codec", avcodec_get_name(a->codec_id), avcodec_get_name(b->codec_id)});
    if (a->width != b->width || a->height != b->height)
        d.push_back({"size", sizeText(a->width, a->height), sizeText(b->width, b->height)});
    if (a->format != b->format)
        d.push_back({"pixel format", pixelFormatText(a->format), pixelFormatText(b->format)});
    if (av_cmp_q(first->time_base, other->time_base) != 0)
        d.push_back(
            {"time base",
             std::to_string(first->time_base.num) + "/" + std::to_string(first->time_base.den),
             std::to_string(other->time_base.num) + "/" + std::to_string(other->time_base.den)});
    const bool hevcCompat =
        a->codec_id == AV_CODEC_ID_HEVC && b->codec_id == AV_CODEC_ID_HEVC &&
        hevcExtradataCompatible(a->extradata, a->extradata_size, b->extradata, b->extradata_size);
    if (!hevcCompat) {
        if (a->extradata_size != b->extradata_size) {
            d.push_back({"codec header", std::to_string(a->extradata_size) + " bytes",
                         std::to_string(b->extradata_size) + " bytes"});
        } else {
            for (int i = 0; i < a->extradata_size; ++i)
                if (a->extradata[i] != b->extradata[i]) {
                    const std::string at = "byte " + std::to_string(i) + " of " +
                                           std::to_string(a->extradata_size) + ": ";
                    d.push_back({"codec header", at + byteText(a->extradata[i]),
                                 at + byteText(b->extradata[i])});
                    break;
                }
        }
    }
    return d;
}

std::vector<StreamDifference> ComparePicture(int firstWidth, int firstHeight, int firstFormat,
                                             const AVFrame *other)
{
    std::vector<StreamDifference> d;
    if (firstWidth != other->width || firstHeight != other->height)
        d.push_back(
            {"size", sizeText(firstWidth, firstHeight), sizeText(other->width, other->height)});
    if (firstFormat != other->format)
        d.push_back({"pixel format", pixelFormatText(firstFormat), pixelFormatText(other->format)});
    return d;
}

std::string DescribeDifferences(const std::vector<StreamDifference> &diffs)
{
    std::string s;
    for (const StreamDifference &x : diffs) {
        if (!s.empty())
            s += "; ";
        s += x.field + " " + x.first + " against " + x.other;
    }
    return s;
}

} // namespace orbiscore
