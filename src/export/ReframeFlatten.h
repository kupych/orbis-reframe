#pragma once

#include <cstdint>
#include <ColorLut.h>       // color::Grade
#include <ViewProjection.h> // view::Pose
#include <functional>
#include <memory>
#include <string>
#include <vector>

// The reproject + encode half of the reframe export: take equirect frames
// straight from stitch::NativeStitchSource in memory, CPU-reproject each against
// the caller-baked pose (exportpipe::RenderRectilinear) -- or take frames the
// GPU already reprojected -- and encode through the hardware encoder the
// machine has (NVENC, Vulkan video or VAAPI) + mux.
// Links system FFmpeg only.

namespace exportpipe {

// The hardware encoders FlattenWriter tries -- NVENC, VAAPI, Vulkan video --
// are probed once per run (a throwaway open of each until one works), on
// the first call to any of these. The probe can take a few hundred
// milliseconds (Vulkan device creation), so the app starts it on a thread
// of its own at startup; the others then wait for it to finish.
void probeHwEncodersInBackground();
// True when one of them can encode on this machine. The UI gates the export
// on this.
bool hwEncoderAvailable();
// The encoder FlattenWriter would pick for the codec ("hevc_vaapi"),
// nullptr when none is usable. For status display.
const char *hwEncoderName(bool h265);
// Why the encoders before the picked one (all of them, when none is) can't
// be used: "hevc_nvenc: libnvidia-encode.so.1 not found; hevc_vaapi: …",
// plus the ORBIS_ENCODER restriction if set. Empty when the first one
// works. For the diagnostics.
std::string hwEncoderReport(bool h265);
// Whether that encoder opens only at a constant QP: its driver offers no
// bitrate control (Intel's low-power encoder without its HuC firmware), so
// an export's size follows the picture instead of the bitrate. For the
// diagnostics.
bool hwEncoderConstantQpOnly(bool h265);

struct ReframeView;
struct PaneView;

// Encoder / muxer configuration, fixed for the whole output file.
struct FlattenConfig {
    std::string out_path;
    int out_w = 1920;
    int out_h = 1080;
    double fps = 30.0;
    bool h265 = true;
    // HEVC Main 10 from P010 frames (addP010Frame) instead of 8-bit Main /
    // NV12; still BT.709 SDR. H.265 only, ignored for H.264. When no
    // encoder opens Main 10 the writer falls back to 8 bits rather than
    // fail: tenBit() / tenBitFallback() say so.
    bool ten_bit = false;
    // Tag the MP4 video track as 360 equirectangular: writes Spherical Video
    // V2 boxes (st3d mono, sv3d/proj/equi) through FFmpeg's muxer and injects
    // the Spherical Video V1 uuid GSpherical XML box in finish().
    bool spherical = false;
    int64_t bitrate_kbps = 40000;
    // Optional AAC audio stream, fed through FlattenWriter::addAudio().
    // audio_sample_rate 0 => video-only output (no audio stream at all).
    int audio_sample_rate = 0;
    int audio_channels = 2;
    int64_t audio_bitrate_kbps = 192;
};

// Feeds one or more clips' frames through a single open encoder + muxer, so a
// multi-clip timeline exports to one file with continuous output PTS and one
// GOP structure (no concat / remux, no extra generation loss). The caller
// drives it clip-by-clip -- open() once, then addEquirectFrame() /
// addNv12Frame() per frame, finish() once.
//
// open() creates the output file (replacing one already there). It stays
// only if finish() completes it: a writer destroyed before that -- a
// failure, a cancel -- removes what it wrote, and an open() that fails
// after creating it removes it at once.
class FlattenWriter {
public:
    FlattenWriter();
    ~FlattenWriter();
    FlattenWriter(const FlattenWriter &) = delete;
    FlattenWriter &operator=(const FlattenWriter &) = delete;

    // Open the encoder + output container. False (with `err`) on failure.
    bool open(const FlattenConfig &cfg, std::string &err);

    // Whether the open encoder writes 10 bits (FlattenConfig::ten_bit, and
    // an encoder took Main 10), and, when 10 bits were asked for but none
    // did, why (each encoder's error; empty otherwise).
    bool tenBit() const;
    const std::string &tenBitFallback() const;

    // The constant QP the open encoder encodes at, because its driver offers
    // no bitrate control (hwEncoderConstantQpOnly); -1 when it holds
    // FlattenConfig::bitrate_kbps. The QP is the one that puts busy footage
    // at about that bitrate; calmer footage comes out smaller.
    int constantQp() const;

    // After a failed open(), add*Frame() or finish(): whether it was the
    // hardware video encoder that failed -- it didn't open although the
    // startup probe found it usable, or it stopped on a frame. Most often
    // the graphics memory (or the card's encoder sessions) ran out; the
    // caller says so in words, with `err` as the detail.
    bool encoderFailed() const;

    // Reproject one in-memory RGBA equirect frame (eqW x eqH) against `pose`
    // (nullptr => static forward view) and
    // encode it, advancing the shared output PTS. For callers that produce
    // equirect frames in-process (stitch::NativeStitchSource) with no
    // intermediate file. `stab` (row-major 3x3, nullptr => identity) is the
    // frame's gyro de-rotation in the sphere frame, applied after `pose`.
    // `colorGrade` (nullptr => neutral) is the Colour panel grade, its LUT
    // included. False (with `err`) on failure.
    bool addEquirectFrame(const uint8_t *eqRgba, int eqW, int eqH, const view::Pose *pose,
                          const float stab[9], const color::Grade *colorGrade, std::string &err);

    // addEquirectFrame for a split picture (RenderRectilinearPanes): each
    // pane with its own pose, the rest of the frame `fillRgba`.
    bool addEquirectPanes(const uint8_t *eqRgba, int eqW, int eqH,
                          const std::vector<PaneView> &panes, uint32_t fillRgba,
                          const float stab[9], const color::Grade *colorGrade, std::string &err);

    // Stabilize and grade an in-memory RGBA equirect frame into an
    // equirectangular output frame (RenderEquirect) and encode it. CPU
    // fallback for 360 equirectangular export.
    bool addSphericalEquirectFrame(const uint8_t *eqRgba, int eqW, int eqH, const float stab[9],
                                   const color::Grade *colorGrade, std::string &err);

    // Encode one already-reprojected tightly-packed NV12 frame (Y plane w*h,
    // then interleaved UV w*h/2), advancing the shared output PTS. For callers
    // that reproject on the GPU (stitch::NativeStitchSource::ReadFlatFrame) --
    // skips RenderRectilinear and the RGBA->NV12 swscale entirely. w x h must
    // equal the FlattenConfig out_w x out_h. False (with `err`) on failure.
    // Into a 10-bit file (tenBit()) the samples are widened exactly: the
    // picture stays 8-bit (a clip without the fused GPU path, the black
    // under a flat clip).
    bool addNv12Frame(const uint8_t *nv12, int w, int h, std::string &err);

    // The same for a P010 frame (stitch::FlatFrame::p010: NV12's layout in
    // 16-bit little-endian samples, the 10-bit code in the high bits), w*h*3
    // bytes. Requires tenBit().
    bool addP010Frame(const uint8_t *p010, int w, int h, std::string &err);

    // Called on every output frame just before it is encoded, with its index
    // (0-based, across the whole file) and its planes (BT.709 limited range):
    // NV12, or P010 when `p010` (tenBit(); strides in bytes either way) --
    // for every add*Frame(), so one overlay pass serves the CPU and the GPU
    // paths (insets). Returning false (with `err`) fails that add. Unset =
    // no hook.
    using FrameHook = std::function<bool(int64_t index, uint8_t *y, int yStride, uint8_t *uv,
                                         int uvStride, bool p010, std::string &err)>;
    void setFrameHook(FrameHook hook);

    // Append `frames` frames of interleaved float32 PCM (FlattenConfig
    // audio_channels wide, at audio_sample_rate) to the audio stream. Audio
    // has its own continuous timeline, independent of the video PTS -- the
    // caller keeps the two in step (audioFramesWritten() vs. frames written /
    // fps). Samples are buffered into whole AAC frames; the tail is flushed by
    // finish(). False (with `err`) on failure, or if the writer was opened
    // without audio.
    bool addAudio(const float *interleaved, int64_t frames, std::string &err);
    // Total audio sample frames handed to addAudio() so far.
    int64_t audioFramesWritten() const;

    // Flush the encoder(s), write the container trailer and close the file.
    // Returns the total frames written across every add*Frame(), or -1
    // (with `err`) on failure -- a packet the muxer refused or a failed
    // close included (an add*Frame() that hit one failed already).
    int64_t finish(std::string &err);

private:
    struct Impl;
    std::unique_ptr<Impl> d;

    // Tail of addEquirectFrame: RenderRectilinear into the output-sized
    // buffer, RGBA->NV12 / P010, encode at the next shared PTS.
    bool encodeFrame(const uint8_t *eqRgba, int eqW, int eqH, const ReframeView &view,
                     std::string &err);
    // The output-sized RGBA buffer -> NV12 / P010, encoded at the next PTS.
    bool encodeRgba(std::string &err);
};

} // namespace exportpipe
