#pragma once

#include "IStitchSource.h"

#include <ClipMetadata.h> // camera::ClipMetadata

#include <ColorLut.h>                            // color::Grade
#include <ViewProjection.h>                      // view::Pose
#include <orbis-core/stitch/FisheyeProjection.h> // orbiscore::StitchGpuParams (value member below)
#include <orbis-core/metadata/FramePts.h>        // orbiscore::FramePts
#include <orbis-core/stitch/SeamWindow.h>        // orbiscore::SeamWindow (value member below)
#include <orbis-core/stitch/SeamColourBlend.h>   // orbiscore::SeamColourBlend (value member below)
#include <orbis-core/stitch/SeamFade.h>          // orbiscore::SeamFadeWindow (value member below)
#include <orbis-core/stitch/SeamFlow.h>          // orbiscore::SeamFlowWindow (value member below)

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

struct AVFrame;

namespace orbiscore {
class FisheyeDemux;
class FisheyeStitcher;
class EacCubeStitcher;
class VulkanVideoDecoder;
class SeamFlowEstimator;
struct Image;
} // namespace orbiscore

namespace render {
class VulkanFisheyeStitcher;
struct VulkanLensInput;
} // namespace render

namespace stitch {

class SeamAnalysis; // ClipSeamAnalysis.h

// One reprojected rectilinear ("flat") frame, tightly packed: NV12 (Y plane
// width*height bytes, then interleaved UV width*height/2), or with `p010`
// the same layout in 16-bit little-endian samples, the 10-bit code in the
// high bits. Produced entirely on the GPU by NativeStitchSource::ReadFlatFrame
// -- no CPU reproject / swscale.
struct FlatFrame {
    std::vector<uint8_t> data;
    bool p010 = false;
    int width = 0;
    int height = 0;
    int64_t timestamp_ms = 0;
    int64_t timestamp_us = 0; // exact (orbiscore::FramePts)
};

// Where the time went in the last all-GPU ReadFrame() / ReadFlatFrame()
// (tools/playback_bench). Mirrors render::StitchTiming plus the decode hand-off.
struct ReadTiming {
    double decodeMs = 0.0;      // readNextPair: waiting for the decoder to hand over a pair
    double fenceWaitMs = 0.0;   // submit -> fence (decode completion + stitch + reproject)
    double stitchGpuMs = -1.0;  // GPU timestamps; < 0 if unavailable
    double reframeGpuMs = -1.0; // ReadFlatFrame only
    double copyMs = 0.0;        // memcpy out of the host-visible buffer
    double seamMs = 0.0;        // depth-aware seam: cost pass + solve (0 when off)
};

// IStitchSource implemented entirely on the cleanroom orbis-core library (lib/orbis-core/):
// the clip's description (camera::ReadClipMetadata) -> orbiscore::FisheyeDemux (2 lens streams) ->
// orbiscore::FisheyeStitcher, all in-process, with true frame-at-time-T random
// access. This is the only IStitchSource backend.
//
// Quality: geometry + feather blend + the clip's lens colour match + pole
// handling (see FisheyeProjection.h), plus the depth-aware seam
// (PreviewStitchConfig::Method::DepthSeam): every frame the seam's cost volume and
// the cut statistics across the band are measured first
// (render::VulkanFisheyeStitcher::measureSeamVk, or orbiscore::MeasureSeamCosts /
// MeasureSeamCutStats on the CPU path), and orbiscore::SeamWindow solves the
// per-azimuth stitch distance, where the lenses meet and how wide the fade
// there is from the frames measured so far; that frame is stitched with
// it. Of
// PreviewStitchConfig, width/height (the equirect output size), lensGuard (the
// trailer lens profile), method and the new stitcher's layers are honoured;
// quality is inert. Stabilization is applied at reprojection time
// (orbiscore::StabConfig), never here.
//
// Open() is cheap (trailer parse + demux open, no stitching). Frames are
// produced on demand in SeekTo/ReadFrame/GetFrame. Not safe to call
// GetFrame/SeekTo/ReadFrame concurrently with each other.
class NativeStitchSource : public IStitchSource {
public:
    NativeStitchSource();
    ~NativeStitchSource() override;

    NativeStitchSource(const NativeStitchSource &) = delete;
    NativeStitchSource &operator=(const NativeStitchSource &) = delete;

    bool Open(const std::string &clip_path, const PreviewStitchConfig &config) override;
    const ClipInfo &GetInfo() const override { return info_; }
    Frame GetFrame(int64_t timestamp_ms) override;
    bool SeekTo(int64_t timestamp_ms) override;
    void SetQuickSeek(bool on) override { quick_seek_ = on; }
    int64_t NearestKeyframeMs(int64_t timestamp_ms) const override;
    void KeyframesAround(int64_t timestamp_ms, int64_t &before, int64_t &after) const override;
    Frame ReadFrame() override;
    const std::string &GetLastError() const override { return last_error_; }
    ReadFailure GetLastFailure() const override;
    GpuFallback GetGpuFallback() const override { return gpu_fallback_; }
    bool UsingProxy() const override { return proxy_ != nullptr; }
    bool HasProxy() const override { return has_proxy_; }
    bool DecodesOnCpu() const override { return demux_ != nullptr && !vaapi_decode_; }

    // True when ReadFlatFrame() can run: the all-GPU path is active and either
    // the fused view pipeline or the reproject pipeline built. Otherwise
    // callers must reproject the equirect from ReadFrame() on the CPU.
    bool GpuReframeAvailable() const;

    // True when the fused fisheye -> view pass is available (ReadViewFrame,
    // and what ReadFlatFrame uses unless ORBIS_FLAT_VIA_EQUIRECT is set).
    bool GpuViewAvailable() const;

    // Reads the next lens pair and renders it on the GPU to an outW x outH
    // rectilinear NV12 frame against `pose` -- straight from the fisheyes
    // (fused pass, one resample) when GpuViewAvailable(), else via a GPU
    // equirect + reproject. `pose` nullptr => the forward view. `stab` (row-major 3x3, nullptr =>
    // identity) is the frame's gyro de-rotation in the sphere frame, applied after `pose` like the
    // viewport. `colorGrade` (nullptr => neutral) is the Colour panel grade, its LUT included. outW
    // must be a multiple of 4, outH a multiple of 2. Advances the playhead like ReadFrame().
    // Returns an empty FlatFrame (data.empty()) at end-of-clip; also on error, with GetLastError()
    // set. Requires GpuReframeAvailable(). NV12 unless SetFlatTenBit(true) asked for P010 and the
    // fused pass runs (the equirect is 8-bit, so the via-equirect path stays NV12): FlatFrame::p010
    // says which.
    FlatFrame ReadFlatFrame(int outW, int outH, const view::Pose *pose,
                            const float stab[9] = nullptr,
                            const color::Grade *colorGrade = nullptr);

    // As above, but the pose and stab matrix come from `perFrame(pts, pose,
    // stab)` (the pose at pts.ms, the stab matrix at the exact pts.sec()),
    // called once the next frame is decoded and its source time is
    // known -- so they are evaluated at that frame's own time. A caller that
    // bakes them from an output index instead (trimIn + i/fps) is off by up to
    // a frame whenever trimIn isn't on a frame boundary: SeekTo lands on the
    // first frame at-or-after it. At the stick mount's ~11 Hz shake that is a
    // phase error large enough to undo most of the stabilization. `pose` is
    // prefilled with a forward view and `stab` with identity.
    using FramePoseFn =
        std::function<void(const orbiscore::FramePts &pts, view::Pose &pose, float stab[9])>;
    FlatFrame ReadFlatFrame(int outW, int outH, const FramePoseFn &perFrame,
                            const color::Grade *colorGrade = nullptr);

    // Reads the next lens pair and renders the full 2:1 stabilized
    // equirectangular sphere straight to NV12 (or P010 when SetFlatTenBit(true))
    // on the GPU. `stabAt` receives the decoded frame's exact timestamp and
    // writes a row-major 3x3 de-rotation matrix (prefilled with identity).
    // Requires GpuViewAvailable(), outW % 4 == 0, outH % 2 == 0.
    using FrameStabFn = std::function<void(const orbiscore::FramePts &pts, float stab[9])>;
    FlatFrame ReadEquirectFrame(int outW, int outH, const FrameStabFn &stabAt,
                                const color::Grade *colorGrade = nullptr);

    // ReadFlatFrame renders P010 instead of NV12 where it can (the 10-bit
    // export). Off by default.
    void SetFlatTenBit(bool on) { flat_ten_bit_ = on; }

    // Decode on the CPU from the start, as without Vulkan video decode (the
    // stitch stays on the GPU: a small part of a clip's graphics memory):
    // for a picture that mustn't take the memory another one needs (a
    // crossfade's layer beside playback on a short card). Before Open().
    void SetCpuDecode(bool on) { cpu_decode_ = on; }

    // Split screen: the frame ReadFlatFrame / ReadViewFrame render divided
    // into views, its panes -- each its rectangle in the frame (x and w
    // multiples of 4, y and h of 2) and its own pose. The first pane's pose
    // (and every pane's stab) comes from the read's perFrame as usual, the
    // others' from `poseAt(ptsMs, pane, pose)` at the same frame time
    // (prefilled with a forward view). What no pane covers is `fillRgba` (R
    // in the low byte). The panes are for the outW x outH the reads ask
    // for; fewer than two = one view filling the frame (the default).
    struct ViewPane {
        int x = 0, y = 0, w = 0, h = 0;
    };
    using PanePoseFn = std::function<void(int64_t ptsMs, int pane, view::Pose &pose)>;
    void SetViewPanes(std::vector<ViewPane> panes, PanePoseFn poseAt, uint32_t fillRgba);

    // The fused pass with RGBA8 output (Frame::rgba, outW x outH): the view
    // as a picture rather than an encoder input -- stills, and the viewport
    // later on. Same pose / stab / grade handling as ReadFlatFrame. Requires
    // GpuViewAvailable(); empty Frame at end-of-clip or on error.
    Frame ReadViewFrame(int outW, int outH, const FramePoseFn &perFrame,
                        const color::Grade *colorGrade = nullptr);

    // Several views of one frame, rendered when the caller is ready (the
    // privacy blur's plate scan: the detector's tiles first, the quad
    // tracker's views once it knows where to look). HoldNextPair decodes the
    // next frame and keeps it; RenderHeldViews renders `views` of it into one
    // canvasW x canvasH RGBA8 canvas (cleared to `clearRgba`; see
    // render::VulkanFisheyeStitcher::renderViewsVk), as often as wanted, with
    // `stab` (the sphere-frame rotation after each pose); ReleaseHeldPair (or
    // the next HoldNextPair / Read*) lets it go. Requires GpuViewAvailable().
    // False at end-of-clip (GetLastError() empty) or on error.
    struct ViewRect {
        view::Pose pose;
        int x = 0, y = 0, w = 0, h = 0;
    };
    bool HoldNextPair(orbiscore::FramePts &pts);
    bool RenderHeldViews(int canvasW, int canvasH, const std::vector<ViewRect> &views,
                         const float stab[9], uint32_t clearRgba, std::vector<uint8_t> &rgba);
    void ReleaseHeldPair();

    // Any number of decoded pairs, kept while the decoder moves on (and
    // across SeekTo) until released -- to hand frames out in reverse
    // (following a plate backwards: decode a stretch forward, then use it
    // from its end). KeepNextPair decodes the next frame and returns its
    // handle (> 0), 0 at end-of-clip (GetLastError() empty) or on error;
    // RenderKeptViews is RenderHeldViews on one of them. Each pair stays in
    // GPU memory (~44 MB at 8K) until ReleaseKeptPair, Open or destruction.
    // Requires GpuViewAvailable().
    int KeepNextPair(orbiscore::FramePts &pts);
    bool RenderKeptViews(int handle, int canvasW, int canvasH, const std::vector<ViewRect> &views,
                         const float stab[9], uint32_t clearRgba, std::vector<uint8_t> &rgba);
    void ReleaseKeptPair(int handle);
    // Bytes of GPU memory one kept pair takes: its decoded pictures (one when
    // both lenses share a stream; 10-bit samples take two bytes).
    size_t KeptPairBytes() const;

    // Per-lens / per-sensor-row capture-time correction in the GPU stitch
    // (orbiscore::StitchGpuParams::rsRot), from `timing.rotationAt`
    // evaluated around each frame's video time; which of the two timings by
    // the frame's own time. The CPU stitch path ignores it.
    using IStitchSource::SetCaptureTiming;
    void SetCaptureTiming(CaptureTiming timing, int64_t untilMs, CaptureTiming after) override;

    // Re-configures the stitch geometry with the seam correction (see
    // IStitchSource::SetSeamCorrection). Cheap; a no-op when unchanged, and
    // for the new stitcher (PreviewStitchConfig::Method::New), which joins the
    // lenses from their calibration alone.
    void SetSeamCorrection(const orbiscore::SeamCorrection &c) override;
    // Likewise the lens colour (IStitchSource::SetLensColour).
    void SetLensColour(const orbiscore::LensColour &c) override;

    // Privacy blur (IStitchSource::SetBlurQuads): added by blurQuadsAt on
    // every path that makes a picture -- equirect, fused view / flat, lens
    // frames for the viewport, the CPU stitch. A frame with more than
    // orbiscore::kMaxBlurQuads is refused on all of them alike.
    bool SetBlurQuads(BlurQuadsFn fn) override;

    // Which lens and sensor row the stitched picture takes direction `eqDir`
    // (unit, equirect / sphere frame) from: lens 0/1 and the row as a fraction
    // of the fisheye height (0 = top). False outside both imaged circles and
    // inside the seam blend, where both lenses contribute. Valid after Open.
    bool SensorRowOf(const double eqDir[3], int &lens, double &rowFrac) const;

    // IStitchSource: the decoded pair in an exportable ring slot
    // (render::VulkanFisheyeStitcher::fillLensFrameVk). Available on the
    // all-GPU path unless ORBIS_PLAYBACK_EQUIRECT is set.
    bool LensFramesAvailable() const override;
    bool ReadLensFrame(render::LensFrame &out) override;
    void TrimLensFrames() override;

    // IStitchSource: the decoders (VulkanVideoDecoder or FisheyeDemux) and the
    // GPU stitch let go, the clip as Open() parsed it kept. While released,
    // the GPU queries (AllGpu, LensFramesAvailable, Gpu*Available) say no
    // and the keyframe lookups know none; every read and SeekTo resumes.
    bool ReleaseGpu() override;
    bool GpuReleased() const override { return gpu_released_; }
    bool ResumeGpu() override;

    // The depth-aware seam's current per-azimuth inverse stitch distance
    // (orbiscore::kSeamDepthBins values, 1/m; all 0 when off or before a frame).
    const float *SeamDepthTable() const { return seam_state_.q; }
    // ... and its blend across the band and colour correction there, as the
    // last frame was stitched with.
    const orbiscore::SeamBlend &SeamBlendState() const { return seam_state_.blend; }
    // ... and the depth measurement's mean confidence on that frame (0..1).
    double SeamDepthConfidence() const { return seam_state_.depthConf; }
    // The new stitcher's seam colour blend as the last frame was stitched
    // with (orbiscore::StitchGpuParams::seamColour's layout; all 0 when off or
    // before a frame).
    const float *SeamColourTable() const { return &seam_colour_table_[0][0]; }
    // ... and the veiling light it took out (StitchGpuParams::seamVeil's
    // layout; likewise).
    const float *SeamVeilTable() const { return &seam_veil_[0][0]; }
    // Decoding and stitching on the GPU (Vulkan video decode + compute
    // stitch), not a CPU fallback.
    bool AllGpu() const { return vdec_ && gpu_; }
    // The lenses decode on the GPU through VA-API, their frames copied to
    // memory for the stitch: a GPU without Vulkan video for the clip's codec.
    bool VaapiDecode() const { return vaapi_decode_; }

    // The clip's seam analysis (stitch::SeamAnalysisFor: its clip, lens
    // guard, seam correction and lens colour, or for the new stitcher's seam
    // colour blend its clip, guard and calibration): a frame it has is
    // stitched with its state, without measuring the seam. On by default;
    // the analysis pass itself turns it off.
    void SetSeamAnalysisEnabled(bool on);

    // For stitch::AnalyseClipSeam: `w` set up as this source's own seam
    // window (baseline, band, lens colour) ...
    void ConfigureSeamWindow(orbiscore::SeamWindow &w) const;
    // ... and the next lens pair decoded and its seam measured into `w`
    // (on w.measureTable(pts)), nothing stitched. False at the end of the
    // clip (GetLastError() empty) or on an error.
    bool MeasureNextSeamFrame(orbiscore::SeamWindow &w, int64_t &pts_ms);

    // Timing of the last all-GPU ReadFrame() / ReadFlatFrame(). Zeroes on the
    // CPU-decode path.
    const ReadTiming &LastReadTiming() const { return last_timing_; }

private:
    // Open()'s decode and stitch half, from the parsed clip: Vulkan video
    // decode + GPU stitch on one device, else CPU decode with the GPU (or
    // CPU) stitch; gpu_fallback_ says what fell back. Also ResumeGpu's.
    // False with last_error_ set when the file can't be opened.
    bool openDecode();
    // A read's or seek's first step: a released source taken up again, and
    // positioned where it was when the read carries on (resume_seek_).
    bool resumeForRead();
    // Open()'s clip, its parts (or their proxies), for openDecode.
    std::vector<orbiscore::ClipPart> lens_sources_;
    // Proxy mode (PreviewStitchConfig::proxy): the camera's preview files give
    // the picture, on the clip's own frame times (ProxyGrid, in the .cpp);
    // null when the full files do.
    struct ProxyGrid;
    std::unique_ptr<ProxyGrid> proxy_;
    // A lens's picture as the stitch has it: the clip's, or its proxy's.
    int lens_w_ = 0, lens_h_ = 0;
    // A proxy's lens size (each lens's part of its stream) and frame time;
    // false with `err` set when its lenses aren't alike or it won't open.
    static bool proxyLensSize(const std::vector<orbiscore::ClipPart> &proxies, int &w, int &h,
                              double &frameUs, std::string &err);
    // The next pair, as the decoders' readNextPair; in proxy mode the next of
    // the clip's frames, showing the proxy frame at its time: `pts->ms` is the
    // clip frame's time, `pts->us` the proxy frame's (the time its picture
    // was taken, which the stabilization follows).
    bool readPairVk(AVFrame *&f0, AVFrame *&f1, orbiscore::FramePts *pts, std::string &err);
    // The last pair read shows the proxy frame the clip frame before it did:
    // its seam is that frame's, not measured again (as a scrub's frame).
    bool picture_repeat_ = false;
    // The seam colour of a frame not measured: a scrub's keeps the last
    // table; a repeat (`solve`) solves it at its own time from the frames
    // measured. Into `p` as heldSeamColour.
    void repeatSeamColour(int64_t pts_ms, orbiscore::StitchGpuParams &p, bool solve);
    bool readPairCpu(orbiscore::Image &a, orbiscore::Image &b, orbiscore::FramePts *pts,
                     std::string &err);
    bool gpu_released_ = false; // ReleaseGpu, until resumed
    bool resume_seek_ = false;  // resumed, a lens frame failed, or a SeekTo failed, with no SeekTo
                                // working since: the next read seeks to resume_from_us_
    // Where the next read carries on (seekFromUs): the last SeekTo's target,
    // or just past the last pair read -- exact, so a resume never hands that
    // pair out again (a ms past its rounded time can still be that pair).
    int64_t resume_from_us_ = 0;
    // The clip time (exact) of the last pair read: in proxy mode the clip
    // frame's, not its picture's (FramePts::us there).
    int64_t last_clip_us_ = 0;

    // gpu_params_ + per-frame RS; no privacy blur (blurQuadsAt).
    orbiscore::StitchGpuParams paramsAt(const orbiscore::FramePts &pts) const;
    // The privacy blur's regions at pts into p.blur, prepared (a degenerate
    // one covers nothing and is left out). False with err set when more than
    // orbiscore::kMaxBlurQuads are left: the frame mustn't be stitched.
    bool blurQuadsAt(const orbiscore::FramePts &pts, orbiscore::StitchGpuParams &p,
                     std::string &err) const;
    // The frame at pts refused for its blur (blurQuadsAt's err): last_error_
    // and GetLastFailure() say so. The source stays past it.
    void refuseFrame(std::string err);
    // What ReadFrame gives for a refused frame: no picture, its time.
    static Frame refusedFrame(const orbiscore::FramePts &pts);
    // A decoded pair, unlocked between uses (the decoder may lock it as a
    // reference frame meanwhile): locked only around each GPU submission.
    struct HeldPair;
    std::map<int, std::unique_ptr<HeldPair>> kept_; // KeepNextPair; the held pair too
    int held_ = 0;                                  // HoldNextPair's handle in kept_, 0 = none
    int next_kept_ = 1;
    // paramsAt() plus the depth-aware seam's table and blend for this frame
    // (seamStateFor; measured on the GPU, advancing in0 / in1 past that
    // submission). Just paramsAt() when it's off.
    orbiscore::StitchGpuParams paramsWithSeam(const orbiscore::FramePts &pts,
                                              render::VulkanLensInput &in0,
                                              render::VulkanLensInput &in1);
    Frame readGpuAllVulkan(); // vdec_ + gpu_->stitchVk (stage 2, all-GPU)
    Frame readCpuDecode();    // demux_ + gpu_->stitch or stitcher_ (stage 1 / CPU)
    void copyGpuTiming();     // gpu_->lastTiming() -> last_timing_
    // Shared body of ReadFlatFrame / ReadViewFrame: decode the next pair and
    // render the view into `out` (NV12 via the equirect, NV12 fused, or RGBA
    // fused). False with last_error_ set on error; false with it empty at EOS.
    enum class FlatPath {
        ViaEquirect,
        FusedNv12,
        FusedP010,
        FusedRgba
    };
    bool readView(int outW, int outH, const FramePoseFn &perFrame, const color::Grade *colorGrade,
                  FlatPath path, std::vector<uint8_t> &out, orbiscore::FramePts &pts);

    // Stage 2: GPU-resident decode -> GPU stitch, nothing on the CPU. Used when
    // both halves init; else vdec_ is null and the stage-1 path runs.
    std::unique_ptr<orbiscore::VulkanVideoDecoder> vdec_;

    std::unique_ptr<orbiscore::FisheyeDemux> demux_;       // CPU decode (stage 1 / fallback)
    std::unique_ptr<orbiscore::FisheyeStitcher> stitcher_; // CPU reference / fallback
    // A clip the camera stitched itself into an equi-angular cubemap (the
    // GoPro MAX; openCube): its CPU stitch, in place of stitcher_, which stays
    // null -- so every seam path stands down. The GPU stitch samples the cube
    // through StitchGpuParams::eacCube.
    std::unique_ptr<orbiscore::EacCubeStitcher> cube_;
    // Open()'s cubemap half: the clip's streams, no lens model, no seam.
    bool openCube(const camera::ClipMetadata &clip, const PreviewStitchConfig &config);
    std::unique_ptr<render::VulkanFisheyeStitcher> gpu_; // GPU stitch (own device or FFmpeg's)
    orbiscore::StitchGpuParams gpu_params_{};            // geometry for gpu_, from stitcher_
    orbiscore::CameraCalibration calib_;                 // what stitcher_ was configured with
    orbiscore::StitchParams params_;
    mutable std::mutex rs_mx_;             // SetCaptureTiming may come from the GUI thread
    CaptureTiming capture_timing_;         // guarded by rs_mx_; frames before capture_until_ms_
    int64_t capture_until_ms_ = INT64_MAX; // guarded by rs_mx_
    CaptureTiming capture_after_;          // guarded by rs_mx_; frames from capture_until_ms_ on
    BlurQuadsFn blur_quads_;               // guarded by rs_mx_
    // The last read refused its frame for its blur (GetLastFailure); reset
    // by every read.
    bool blur_refused_ = false;
    // The depth-aware seam's state for the frame at pts_ms into seam_state_:
    // the frames measured so far (seam_window_), this one measured first by
    // `measure`, which fills seam_costs_ / cut_stats_ with the cut
    // statistics measured on the table it is given. False (seam_state_ as
    // it was) when the measurement fails.
    bool seamStateFor(int64_t pts_ms, const std::function<bool(const float *q)> &measure);
    std::string clip_path_;
    PreviewStitchConfig::LensGuard lens_guard_ = PreviewStitchConfig::LensGuard::Premium;
    PreviewStitchConfig::Method method_ = PreviewStitchConfig::Method::DepthSeam; // Open()'s
    std::optional<LensCalibration> lens_calibration_;
    bool analysis_enabled_ = true;
    bool analysis_dirty_ = true;             // look the analysis up again before the next frame
    std::shared_ptr<SeamAnalysis> analysis_; // stitch::SeamAnalysisFor, or none
    orbiscore::SeamWindow seam_window_;      // depth-aware seam: the frames so far
    orbiscore::SeamState seam_state_;        // ... the last frame's state
    std::unique_ptr<orbiscore::SeamCosts> seam_costs_;   // a frame's cost volume (scratch)
    std::unique_ptr<orbiscore::SeamCutStats> cut_stats_; // ... and cut statistics (scratch)
    bool seam_colour_on_ = false;                        // Open()'s seamColourBlendOn()
    bool quick_seek_ = false;  // SetQuickSeek: the next SeekTo without pre-roll
    bool scrub_frame_ = false; // ... and the frame read after it unmeasured
    orbiscore::SeamColourWindow seam_colour_window_;             // its frames played so far
    float seam_colour_table_[orbiscore::kSeamDepthBins][3] = {}; // ... the last frame's table
    float seam_veil_[orbiscore::kSeamDepthBins][3] = {};         // ... and veiling light
    // The new stitcher's seam flow: Open()'s seamFlowOn() where the flow can
    // be estimated (a GPU stitch, or OpenCV for the CPU's) and the lenses share
    // an overlap, and its grid. With a GPU stitch it is measured, windowed
    // and kept there (VulkanFisheyeStitcher::measureSeamFlowVk);
    // seam_flow_gpu_ says its texture holds a field of this stretch (kept
    // for a scrub's frames). Without one, on the CPU: the frames so far and
    // the last frame's field (the one stitched with, kept likewise).
    bool seam_flow_on_ = false;
    bool seam_flow_wanted_ = false; // seam_flow_on_ as Open() set it, before settleSeamFlow
    orbiscore::SeamFlowGrid seam_flow_grid_;
    bool seam_flow_gpu_ = false;
    orbiscore::SeamFlowWindow seam_flow_window_;
    // With the seam colour blend, its frames' patch means for the fade
    // between the lenses (SeamFade.h), alongside the flow's.
    orbiscore::SeamFadeWindow seam_fade_window_;
    std::shared_ptr<const orbiscore::SeamFlowField> seam_flow_field_;
    std::unique_ptr<orbiscore::SeamFlowStrips> seam_flow_strips_; // a frame's strips (scratch)
    // Shared, not unique: its deleter comes with it from where it's made,
    // so a build without OpenCV (no estimator) needn't link one.
    std::shared_ptr<orbiscore::SeamFlowEstimator> seam_flow_estimator_;
    // The flow of the strips in seam_flow_strips_ added to the window and
    // the window's field solved into seam_flow_field_ (the CPU's seam flow).
    // False (the field as it was) when it can't be estimated.
    bool addSeamFlow();
    // Open()'s last step, once the stitch is known: the seam flow off where
    // nothing can estimate it.
    void settleSeamFlow();
    // SeekTo's parts: the decoder positioned at t, and the frames before t
    // the new stitcher's layers pool measured (the seam colour blend's window,
    // the seam flow's window; the decoder left before t).
    // SeekTo to the microsecond: the first frame whose clip time (exact) is
    // `from_us` or later. A resume carries on with it past the last frame
    // read (its time + 1).
    bool seekFromUs(int64_t from_us);
    bool seekDecoder(int64_t from_us);
    bool preRollSeam(int64_t from_us);
    // A series of photos (camera::ClipMetadata::photoCount): each frame a
    // picture of its own, far in time from the one before, so the seam's
    // windows (the old stitcher's seam, the colour blend, the flow and its
    // fade) hold that frame alone -- emptied as each is read
    // (forgetSeamFrames) -- and a seek measures nothing before its frame.
    bool stills_ = false;
    void forgetSeamFrames();
    // The CPU decode's lens pictures, kept from frame to frame: a fresh
    // pair is two 106 MB buffers for each photo of an X5 series.
    orbiscore::Image cpu_lens_[2];
    // The next lens pair decoded and measured, nothing stitched (the
    // pre-roll): its colour in the overlap at the template's geometry into
    // cut_stats_ (with the seam colour blend), and from `flowFrom` on its
    // seam flow -- on the GPU into its window, else its strips into
    // seam_flow_strips_ (*flowMeasured says whether, for addSeamFlow). A
    // pair at or after `untilUs` (the seek's own frame, measured when it's
    // read) is read but not measured: on the GPU measuring the flow adds it.
    // Both bounds are clip times to the microsecond (last_clip_us_).
    // *colourMeasured says whether cut_stats_ holds the pair's colour. A
    // measurement that fails is left out as playback leaves it out
    // (seamMeasureFailed). False at the end (last_error_ empty) or when the
    // pair can't be read (last_error_ says why).
    bool measureNextSeamFrame(int64_t &pts_ms, int64_t flowFromUs, int64_t untilUs,
                              bool *colourMeasured, bool *flowMeasured);
    // A frame's seam measurement on the GPU failed: warned about once, and
    // the seam flow off from the next frame on (the colour blend still
    // measures). Playing on and a seek's pre-roll both.
    void seamMeasureFailed(const std::string &err);
    // The seam colour blend for the frame at pts_ms into `p`: `measure`
    // fills cut_stats_ at the template's geometry and the frame is pooled
    // with the frames in its window before it (seam_colour_window_). False when it can't
    // (measure failed): `p` without it.
    // The last frame's seam colour blend into `p`, for a scrub's passing
    // frame (none measured).
    void heldSeamColour(orbiscore::StitchGpuParams &p) const;
    bool applySeamColour(int64_t pts_ms, orbiscore::StitchGpuParams &p,
                         const std::function<bool()> &measure);
    bool seam_warned_ = false;
    double seam_ms_ = 0.0; // the last paramsWithSeam(), for ReadTiming::seamMs
    ClipInfo info_;
    int eq_w_ = 0;
    int eq_h_ = 0;
    bool flat_ten_bit_ = false;   // SetFlatTenBit
    bool cpu_decode_ = false;     // SetCpuDecode
    bool vaapi_decode_ = false;   // demux_ decodes on VA-API (openDecode)
    bool has_proxy_ = false;      // HasProxy
    std::vector<ViewPane> panes_; // SetViewPanes
    PanePoseFn pane_pose_;
    uint32_t pane_fill_ = 0;
    std::string last_error_;
    GpuFallback gpu_fallback_;
    ReadTiming last_timing_;
};

// The clip's lens profile for a lens-guard choice; null for none (bare lens)
// and when the file doesn't carry it.
const orbiscore::LensProfile *LensGuardProfile(const camera::ClipMetadata &clip,
                                               PreviewStitchConfig::LensGuard guard);

// The calibration of a dual-fisheye clip (its two lenses in one file or one
// each; the decoders open them from the lenses' sources) and `params` set up
// for the lens guard. False with `err` set for any other clip. `*guardFound`
// (if given) is false when the file has no usable profile for the guard and
// the stitch takes the lens as bare.
// `calibration` (may be null): the camera's own lens calibration, used in
// place of the file's when it was measured against this file's (else the
// file's, with a log line); the guard is in it, so no profile goes on top.
// `modelCorrection`: with the file's calibration, apply the camera model's
// correction to it (ClipMetadata::lensCorrection) -- the new stitcher.
// The old one, and its per-clip seam fit, start from the file's as it is:
// that fit measures the same correction itself, and projects keep what it measured.
bool DualFisheyeStitchSetup(const camera::ClipMetadata &clip, PreviewStitchConfig::LensGuard guard,
                            const LensCalibration *calibration, bool modelCorrection,
                            orbiscore::CameraCalibration &calib, orbiscore::StitchParams &params,
                            std::string &err, bool *guardFound = nullptr);

// Returns a fresh, un-Open()'d stitch source (always a NativeStitchSource,
// which opens dual-fisheye clips and the cameras' own cubemaps alike).
// Kept as a factory so a second backend could slot back in without touching
// callers.
std::unique_ptr<IStitchSource> MakeStitchSource();

} // namespace stitch
