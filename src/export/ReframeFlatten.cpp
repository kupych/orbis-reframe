#include "ReframeFlatten.h"

#include "ReframeRenderer.h"
#include "SpatialMetadata.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/opt.h>
#include <libavutil/spherical.h>
#include <libavutil/stereo3d.h>
#include <libswscale/swscale.h>
}

#include <orbis-core/DynamicLibrary.h>

#include "GpuChoice.h" // core::gpuChoice
#include "Log.h"
#include "OutputSettings.h" // OutputSettings::bitrateKbpsFor
#include "VulkanHwDevice.h" // core::sharedVulkanDevice

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace exportpipe {

namespace {

std::string avErr(const std::string &what, int errnum)
{
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(errnum, buf, sizeof(buf));
    return what + ": " + buf;
}

struct Encoder {
    AVFormatContext *fmt = nullptr;
    AVCodecContext *ctx = nullptr;
    AVStream *stream = nullptr;
    // The frame each picture is put into before it's encoded: NV12, or P010
    // when the encoder opened at 10 bits (tenBit).
    SwsContext *toYuv = nullptr; // RGBA -> frame's format (addEquirectFrame)
    AVFrame *frame = nullptr;
    bool tenBit = false;
    AVPacket *pkt = nullptr;
    // Hardware-surface encoders (Vulkan video, VAAPI): `frame` is uploaded into
    // `hw` before it's sent to the encoder. All nullptr when the encoder
    // takes CPU frames as they are (NVENC).
    AVBufferRef *hwDevice = nullptr;
    AVBufferRef *hwFrames = nullptr;
    AVFrame *hw = nullptr;
    // The encoder's constant QP when its driver offers no bitrate control
    // (FlattenWriter::constantQp), else -1: VBR at the configured bitrate.
    int constantQp = -1;
    // The hardware video encoder failed: it didn't open although the probe
    // found it usable, or it failed on a frame (FlattenWriter::encoderFailed).
    bool encoderFailed = false;
    // Writing a packet into the file failed (the muxer refused it, or the
    // disk): the file is broken, not the encoder.
    bool writeFailed = false;
    // avio_open() made (or emptied) the output file: it is this writer's to
    // finish or to remove.
    bool fileOpened = false;
    // Optional AAC audio stream (FlattenConfig::audio_sample_rate > 0).
    AVCodecContext *actx = nullptr;
    AVStream *astream = nullptr;
    AVFrame *aframe = nullptr;
};

void closeEncoder(Encoder &e)
{
    if (e.aframe)
        av_frame_free(&e.aframe);
    if (e.actx)
        avcodec_free_context(&e.actx);
    if (e.hw)
        av_frame_free(&e.hw);
    if (e.hwFrames)
        av_buffer_unref(&e.hwFrames);
    if (e.hwDevice)
        av_buffer_unref(&e.hwDevice);
    if (e.toYuv) {
        sws_freeContext(e.toYuv);
        e.toYuv = nullptr;
    }
    if (e.frame)
        av_frame_free(&e.frame);
    if (e.pkt)
        av_packet_free(&e.pkt);
    if (e.ctx)
        avcodec_free_context(&e.ctx);
    if (e.fmt) {
        if (!(e.fmt->oformat->flags & AVFMT_NOFILE) && e.fmt->pb)
            avio_closep(&e.fmt->pb);
        avformat_free_context(e.fmt);
        e.fmt = nullptr;
    }
}

// FFmpeg ships the *_nvenc encoders whether or not the NVIDIA driver is
// installed; the driver library is loaded when the encoder is opened, so
// look for it first: its absence is what the "install libnvidia-encode1"
// hint is for (on Windows the driver always brings it).
#ifdef _WIN32
constexpr const char *kNvencLibrary = "nvEncodeAPI64.dll";
#else
constexpr const char *kNvencLibrary = "libnvidia-encode.so.1";
#endif

bool nvencLibraryPresent() { return orbiscore::DynamicLibrary(kNvencLibrary).loaded(); }

// The backends openEncoder() tries, in order: NVENC, then VAAPI (the
// on-by-default route in Mesa; Vulkan video encode is still opt-in on RADV
// and off on recent Intel GPUs), then Vulkan video. ORBIS_ENCODER
// ("nvenc" / "vaapi" / "vulkan") restricts the choice to one backend; any
// other value is reported once and ignored.
struct Backends {
    const char *names[2][3] = {}; // [h265][i]
    int count = 0;
    const char *only = nullptr; // ORBIS_ENCODER as accepted, else nullptr
};

const Backends &backends()
{
    static const Backends b = [] {
        static const char *const all[2][3] = {{"h264_nvenc", "h264_vaapi", "h264_vulkan"},
                                              {"hevc_nvenc", "hevc_vaapi", "hevc_vulkan"}};
        static const char *const kinds[3] = {"nvenc", "vaapi", "vulkan"};
        Backends out;
        const char *env = std::getenv("ORBIS_ENCODER");
        for (int k = 0; k < 3; ++k)
            if (env && !std::strcmp(env, kinds[k]))
                out.only = kinds[k];
        if (env && *env && !out.only)
            std::fprintf(stderr, "ORBIS_ENCODER=%s isn't nvenc, vaapi or vulkan; trying all\n",
                         env);
        for (int k = 0; k < 3; ++k) {
            if (out.only && std::strcmp(out.only, kinds[k]))
                continue;
            out.names[0][out.count] = all[0][k];
            out.names[1][out.count] = all[1][k];
            ++out.count;
        }
        return out;
    }();
    return b;
}

AVHWDeviceType deviceFor(const char *encName)
{
    if (std::strstr(encName, "_vulkan"))
        return AV_HWDEVICE_TYPE_VULKAN;
    if (std::strstr(encName, "_vaapi"))
        return AV_HWDEVICE_TYPE_VAAPI;
    return AV_HWDEVICE_TYPE_NONE;
}

// The rate control on a hardware-surface encoder (VAAPI, Vulkan video): VBR
// at the context's bit_rate, or with `qp` >= 0 that constant QP. The
// constant QP is the fallback for drivers that offer no bitrate control --
// Intel's low-power encoder without its HuC firmware reports CQP only, and
// an explicit VBR then fails the open.
void setHwRateControl(AVCodecContext *ctx, AVHWDeviceType type, int qp)
{
    const bool cqp = qp >= 0;
    if (cqp) {
        ctx->bit_rate = 0;
        ctx->rc_max_rate = 0;
        av_opt_set_int(ctx->priv_data, "qp", qp, 0);
    }
    if (type == AV_HWDEVICE_TYPE_VULKAN)
        av_opt_set(ctx->priv_data, "rc_mode", cqp ? "cqp" : "vbr", 0);
    else
        av_opt_set(ctx->priv_data, "rc_mode", cqp ? "CQP" : "VBR", 0);
}

// The constant QP that stands in for the export's bitrate when the encoder
// can't hold one. Measured with NVENC (constant QP against the export's own
// VBR) on 1080p30 reframed ride footage: QP 18 gives the Standard quality's
// rate for H.264 and H.265 alike, and each halving of the rate takes ~4.5 QP
// more; calmer footage comes out smaller at the same QP. HEVC's QP means the
// same step size at 10 bits, so Main 10 takes the same value.
int constantQpFor(const FlattenConfig &p)
{
    const double standard = double(OutputSettings::bitrateKbpsFor(p.out_w, p.out_h, p.fps, p.h265));
    const double ratio = std::max(double(p.bitrate_kbps), 1.0) / standard;
    return std::clamp(int(std::lround(18.0 - 4.5 * std::log2(ratio))), 10, 40);
}

// The Vulkan device's vendor: NVIDIA cards should keep steering at NVENC --
// FFmpeg's Vulkan encoders are slower and lower quality there, and silently
// picking them would hide the "install libnvidia-encode1" hint.
bool vulkanDeviceIsNvidia(AVBufferRef *device)
{
    auto *dctx = reinterpret_cast<AVHWDeviceContext *>(device->data);
    auto *vk = reinterpret_cast<AVVulkanDeviceContext *>(dctx->hwctx);
    if (!vk->get_proc_addr)
        return false;
    auto getProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        vk->get_proc_addr(vk->inst, "vkGetPhysicalDeviceProperties"));
    if (!getProps)
        return false;
    VkPhysicalDeviceProperties props{};
    getProps(vk->phys_dev, &props);
    return props.vendorID == 0x10de;
}

// Whether `encName` can run on this machine: the encoder exists in this
// FFmpeg, its driver is there (NVENC's library; a device for the
// hardware-surface encoders), and a throwaway avcodec_open2 at 1080p
// succeeds. Finding the library or creating the device alone doesn't prove
// the GPU can encode (an NVIDIA driver / library mismatch, Intel ANV and
// RADV without Vulkan encode, the decode-only nvidia-vaapi-driver): the
// open is what makes the probe match what export will actually pick. On
// success a hardware-surface encoder's device is handed back in
// `deviceOut` (caller unrefs) for the export to run on; on failure `why`
// says what was missing. The hardware-surface encoders are opened with the
// export's VBR, and when that fails at constant QP: `constantQpOnly` says the
// driver took only the latter. `vaapiNode`: the DRM node a VAAPI device
// opens, nullptr for libva's default.
bool encoderUsableOn(const char *encName, const char *vaapiNode, AVBufferRef **deviceOut,
                     bool &constantQpOnly, std::string &why)
{
    constantQpOnly = false;
    const AVCodec *enc = avcodec_find_encoder_by_name(encName);
    if (!enc) {
        why = "not in this FFmpeg build";
        return false;
    }
    const AVHWDeviceType dev = deviceFor(encName);
    AVBufferRef *hw = nullptr;
    if (dev == AV_HWDEVICE_TYPE_NONE) {
        if (!nvencLibraryPresent()) {
            why = std::string(kNvencLibrary) + " not found";
            return false;
        }
    } else if (dev == AV_HWDEVICE_TYPE_VULKAN) {
        // The decoders' device, not a second one: no second VkDevice, and the
        // encoder's submissions take the same queue locks as the stitch's.
        hw = core::sharedVulkanDevice();
        if (!hw) {
            why = "no Vulkan device";
            return false;
        }
        if (vulkanDeviceIsNvidia(hw)) {
            av_buffer_unref(&hw);
            why = "skipped on NVIDIA (NVENC is used there)";
            return false;
        }
    } else {
        const int ret = av_hwdevice_ctx_create(&hw, dev, vaapiNode, nullptr, 0);
        if (ret < 0) {
            why = avErr("no VAAPI device", ret);
            return false;
        }
    }
    // Throwaway open at export-like settings. NVENC takes NV12 as it is; the
    // hardware-surface encoders need a frames context at open (Vulkan video
    // outright, VAAPI to bind the surfaces).
    const auto openOnce = [&](int qp) {
        AVCodecContext *ctx = avcodec_alloc_context3(enc);
        AVBufferRef *frames = nullptr;
        int ret = AVERROR(ENOMEM);
        if (ctx) {
            ctx->width = 1920;
            ctx->height = 1080;
            ctx->time_base = {1, 30};
            ctx->framerate = {30, 1};
            if (!hw) {
                ctx->pix_fmt = AV_PIX_FMT_NV12;
            } else {
                ctx->pix_fmt =
                    dev == AV_HWDEVICE_TYPE_VULKAN ? AV_PIX_FMT_VULKAN : AV_PIX_FMT_VAAPI;
                ctx->sw_pix_fmt = AV_PIX_FMT_NV12;
                ctx->hw_device_ctx = av_buffer_ref(hw);
                ctx->bit_rate = 10'000'000;
                ctx->rc_max_rate = ctx->bit_rate * 3 / 2;
                setHwRateControl(ctx, dev, qp);
                frames = av_hwframe_ctx_alloc(hw);
                if (frames) {
                    auto *fc = reinterpret_cast<AVHWFramesContext *>(frames->data);
                    fc->format = ctx->pix_fmt;
                    fc->sw_format = AV_PIX_FMT_NV12;
                    fc->width = ctx->width;
                    fc->height = ctx->height;
                    ret = av_hwframe_ctx_init(frames);
                    if (ret == 0)
                        ctx->hw_frames_ctx = av_buffer_ref(frames);
                }
            }
            if (!hw || ctx->hw_frames_ctx)
                ret = avcodec_open2(ctx, enc, nullptr);
        }
        avcodec_free_context(&ctx);
        av_buffer_unref(&frames);
        return ret;
    };
    int ret = openOnce(-1);
    if (ret < 0 && hw) {
        // Any valid QP: only whether it opens counts here.
        const int vbrRet = ret;
        ret = openOnce(18);
        if (ret == 0) {
            constantQpOnly = true;
            core::log::Info("export encoder %s: %s; constant QP opens\n", encName,
                            avErr("VBR open failed", vbrRet).c_str());
        }
    }
    if (ret < 0) {
        av_buffer_unref(&hw);
        why = avErr("open failed", ret);
        return false;
    }
    if (deviceOut)
        *deviceOut = hw;
    else
        av_buffer_unref(&hw);
    return true;
}

// encoderUsableOn, with VAAPI on the app's GPU (core::gpuChoice) first: libva's
// default node is the first GPU, the integrated one on a laptop with two.
// The encoder takes its frames from system memory, so when the app's GPU
// can't encode (the decode-only nvidia-vaapi-driver) another GPU's encoder
// still does: libva's default after it.
bool encoderUsable(const char *encName, AVBufferRef **deviceOut, bool &constantQpOnly,
                   std::string &why)
{
    if (deviceFor(encName) != AV_HWDEVICE_TYPE_VAAPI)
        return encoderUsableOn(encName, nullptr, deviceOut, constantQpOnly, why);
    const core::GpuInfo *gpu = core::gpuChoice().best();
    if (!gpu || !gpu->hasRenderNode)
        return encoderUsableOn(encName, nullptr, deviceOut, constantQpOnly, why);
    const std::string node = "/dev/dri/renderD" + std::to_string(gpu->renderMinor);
    if (encoderUsableOn(encName, node.c_str(), deviceOut, constantQpOnly, why))
        return true;
    std::string defaultWhy;
    if (encoderUsableOn(encName, nullptr, deviceOut, constantQpOnly, defaultWhy)) {
        core::log::Info("export encoder %s: not on %s (%s); on libva's default device\n", encName,
                        node.c_str(), why.c_str());
        return true;
    }
    why = node + ": " + why + "; default device: " + defaultWhy;
    return false;
}

// One run's probe, per codec: the backends tried in order up to the first
// usable one, why each before it isn't, and the picked one's device, kept
// so the export runs on it instead of creating another (and on AMD / Intel
// opening a second throwaway encoder). Backends after the picked one are
// only probed if its real open fails (openEncoder). The device lives as
// long as the process.
struct Probe {
    const char *picked = nullptr;
    AVBufferRef *device = nullptr; // the picked hardware-surface encoder's
    bool constantQpOnly = false;   // the picked one opens only at constant QP
    std::string report;            // "hevc_nvenc: …; hevc_vaapi: …"
};

const Probe &probe(bool h265)
{
    static Probe probes[2];
    static std::once_flag once;
    std::call_once(once, [] {
        const Backends &b = backends();
        for (int codec = 0; codec < 2; ++codec) {
            Probe &pr = probes[codec];
            for (int i = 0; i < b.count && !pr.picked; ++i) {
                const char *name = b.names[codec][i];
                std::string why;
                if (encoderUsable(name, &pr.device, pr.constantQpOnly, why))
                    pr.picked = name;
                else
                    pr.report += (pr.report.empty() ? "" : "; ") + std::string(name) + ": " + why;
            }
            core::log::Info("export encoder %s: %s%s%s%s\n", codec ? "H.265" : "H.264",
                            pr.picked ? pr.picked : "none",
                            pr.constantQpOnly ? " (constant QP only)" : "",
                            pr.report.empty() ? "" : " -- not usable: ", pr.report.c_str());
        }
    });
    return probes[h265];
}

} // namespace

void probeHwEncodersInBackground()
{
    std::thread([] { probe(false); }).detach();
}

bool hwEncoderAvailable() { return probe(false).picked || probe(true).picked; }

const char *hwEncoderName(bool h265) { return probe(h265).picked; }

bool hwEncoderConstantQpOnly(bool h265) { return probe(h265).constantQpOnly; }

std::string hwEncoderReport(bool h265)
{
    const Probe &pr = probe(h265);
    std::string r = pr.report;
    if (backends().only)
        r += (r.empty() ? "" : "; ") + std::string("ORBIS_ENCODER=") + backends().only;
    return r;
}

namespace {

// One candidate of openEncoder()'s loop: configure a codec context for
// `encName` -- already probed usable, on `e.hwDevice` for the
// hardware-surface encoders -- at the export's settings and try
// avcodec_open2(). `tenBit`: HEVC Main 10 from P010 frames (the probe opened
// 8-bit only, so this open is the first that tries it). False leaves `err`
// saying why; openEncoder() cleans the codec-side bits out of `e` so the next
// name can be tried. `qp` >= 0: a hardware-surface encoder at that constant
// QP instead of the bitrate (its driver offers no bitrate control).
bool tryEncoder(const char *encName, const FlattenConfig &p, bool tenBit, int qp, Encoder &e,
                std::string &err)
{
    const AVPixelFormat swFormat = tenBit ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12;
    const AVCodec *enc = avcodec_find_encoder_by_name(encName);
    const AVHWDeviceType deviceType = deviceFor(encName);
    e.ctx = avcodec_alloc_context3(enc);
    if (!e.ctx) {
        err = "cannot allocate the encoder context";
        return false;
    }
    e.ctx->width = p.out_w;
    e.ctx->height = p.out_h;
    const AVRational tb = av_d2q(1.0 / p.fps, 1000000);
    e.ctx->time_base = tb;
    e.ctx->framerate = av_inv_q(tb);
    if (deviceType == AV_HWDEVICE_TYPE_NONE) {
        e.ctx->pix_fmt = swFormat;
    } else {
        // *_vulkan / *_vaapi take hardware surfaces only; the NV12 / P010
        // frames are uploaded into `e.hw` before each send (drainEncoder).
        // sw_pix_fmt tells the encoder what those surfaces carry.
        e.ctx->pix_fmt =
            deviceType == AV_HWDEVICE_TYPE_VULKAN ? AV_PIX_FMT_VULKAN : AV_PIX_FMT_VAAPI;
        e.ctx->sw_pix_fmt = swFormat;
        e.ctx->hw_device_ctx = av_buffer_ref(e.hwDevice);
        if (!e.ctx->hw_device_ctx) {
            err = "cannot reference the hardware device";
            return false;
        }
        e.hwFrames = av_hwframe_ctx_alloc(e.hwDevice);
        if (!e.hwFrames) {
            err = "cannot allocate hardware frames context";
            return false;
        }
        auto *fc = reinterpret_cast<AVHWFramesContext *>(e.hwFrames->data);
        fc->format = e.ctx->pix_fmt;
        fc->sw_format = swFormat;
        fc->width = p.out_w;
        fc->height = p.out_h;
        if (av_hwframe_ctx_init(e.hwFrames) < 0) {
            err = "init hardware frames context";
            return false;
        }
        // Vulkan video requires the frames context at open (VAAPI would
        // derive one from the device); the uploaded frames come out of it.
        e.ctx->hw_frames_ctx = av_buffer_ref(e.hwFrames);
        if (!e.ctx->hw_frames_ctx) {
            err = "cannot reference the hardware frames context";
            return false;
        }
        e.hw = av_frame_alloc();
        if (!e.hw) {
            err = "cannot allocate hardware frame";
            return false;
        }
    }
    // BT.709 limited range, matching reframe_reproject.comp and the swscale
    // setup below; tagged so players don't have to guess.
    e.ctx->color_range = AVCOL_RANGE_MPEG;
    e.ctx->colorspace = AVCOL_SPC_BT709;
    e.ctx->color_primaries = AVCOL_PRI_BT709;
    e.ctx->color_trc = AVCOL_TRC_BT709;
    e.ctx->bit_rate = p.bitrate_kbps * 1000;
    // VBR peak headroom for busy scenes; the average stays at bit_rate.
    e.ctx->rc_max_rate = e.ctx->bit_rate * 3 / 2;
    e.ctx->gop_size = std::max(1, static_cast<int>(std::lround(p.fps)) * 2);
    if (e.fmt->oformat->flags & AVFMT_GLOBALHEADER)
        e.ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    // Main 10 asked for outright rather than left to each encoder's
    // inference from the input format (NVENC takes it as its own option).
    if (tenBit)
        e.ctx->profile = AV_PROFILE_HEVC_MAIN_10;
    if (deviceType == AV_HWDEVICE_TYPE_NONE) {
        if (tenBit)
            av_opt_set(e.ctx->priv_data, "profile", "main10", 0);
        av_opt_set(e.ctx->priv_data, "preset", "p5", 0);
        av_opt_set(e.ctx->priv_data, "tune", "hq", 0);
        av_opt_set(e.ctx->priv_data, "rc", "vbr", 0);
    } else {
        setHwRateControl(e.ctx, deviceType, qp);
        if (deviceType == AV_HWDEVICE_TYPE_VULKAN) {
            av_opt_set(e.ctx->priv_data, "tune", "hq", 0);
            av_opt_set(e.ctx->priv_data, "usage", "transcode", 0);
            av_opt_set(e.ctx->priv_data, "content", "camera", 0);
        }
    }

    int ret = avcodec_open2(e.ctx, enc, nullptr);
    if (ret < 0) {
        // The probe passed at 1080p but the real open failed (e.g. a size the
        // backend can't encode): openEncoder() drops this candidate's state
        // and tries the next name.
        err = avErr("open failed", ret);
        return false;
    }
    return true;
}

// `tenBitWhy`: why a requested Main 10 fell back to 8 bits (else untouched).
bool openEncoder(const FlattenConfig &p, Encoder &e, std::string &tenBitWhy, std::string &err)
{
    avformat_alloc_output_context2(&e.fmt, nullptr, nullptr, p.out_path.c_str());
    if (!e.fmt) {
        err = "cannot infer output container from " + p.out_path;
        return false;
    }

    // The probe's pick first, on its device; the backends after it only if
    // the real open fails (a size the 1080p probe didn't catch), probed here.
    // A 10-bit export tries every backend at Main 10 first, then the same
    // again at 8 bits, so it never fails for want of Main 10 alone.
    const Probe &pr = probe(p.h265);
    const Backends &b = backends();
    const char *encName = nullptr;
    std::string why;
    const bool wantTenBit = p.ten_bit && p.h265;
    for (int pass = wantTenBit ? 0 : 1; pass < 2 && !encName; ++pass) {
        const bool tenBit = pass == 0;
        why = pr.report;
        for (int i = 0; i < b.count && pr.picked && !encName; ++i) {
            const char *name = b.names[p.h265][i];
            const bool isPick = name == pr.picked;
            if (!isPick && why.find(std::string(name) + ":") != std::string::npos)
                continue; // the probe already found it unusable
            err.clear();
            bool constantQpOnly = false;
            if (isPick) {
                if (pr.device)
                    e.hwDevice = av_buffer_ref(pr.device);
                constantQpOnly = pr.constantQpOnly;
            } else if (!encoderUsable(name, &e.hwDevice, constantQpOnly, err)) {
                why += (why.empty() ? "" : "; ") + std::string(name) + ": " + err;
                continue;
            }
            const int qp = constantQpOnly ? constantQpFor(p) : -1;
            if (tryEncoder(name, p, tenBit, qp, e, err)) {
                encName = name;
                e.tenBit = tenBit;
                e.constantQp = qp;
                break;
            }
            // Drop whatever the failed candidate left behind.
            if (e.hw)
                av_frame_free(&e.hw);
            if (e.hwFrames)
                av_buffer_unref(&e.hwFrames);
            if (e.ctx)
                avcodec_free_context(&e.ctx);
            if (e.hwDevice)
                av_buffer_unref(&e.hwDevice);
            why += (why.empty() ? "" : "; ") + std::string(name) + ": " + err;
        }
        if (!encName && tenBit) {
            tenBitWhy = why;
            std::fprintf(stderr, "export: no encoder opened HEVC Main 10 (%s); encoding 8-bit\n",
                         why.c_str());
        }
    }
    if (!encName) {
        e.encoderFailed = pr.picked != nullptr;
        if (b.only)
            why += (why.empty() ? "" : "; ") + std::string("ORBIS_ENCODER=") + b.only;
        err = "no usable hardware encoder" + (why.empty() ? std::string() : " (" + why + ")");
        return false;
    }
    int ret = 0;

    e.stream = avformat_new_stream(e.fmt, nullptr);
    if (!e.stream) {
        err = "cannot add the video stream";
        return false;
    }
    if ((ret = avcodec_parameters_from_context(e.stream->codecpar, e.ctx)) < 0) {
        err = avErr("set the video stream's parameters", ret);
        return false;
    }
    e.stream->time_base = e.ctx->time_base;

    if (p.spherical) {
        // Spherical Video V2 boxes (st3d mono, sv3d/proj/equi): FFmpeg's MP4
        // muxer emits them from stream side data when unofficial extensions
        // are allowed. V1 uuid XML is injected in finish().
        e.fmt->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL;
        size_t sphSize = 0;
        AVSphericalMapping *sph = av_spherical_alloc(&sphSize);
        if (!sph) {
            err = "cannot allocate spherical metadata";
            return false;
        }
        sph->projection = AV_SPHERICAL_EQUIRECTANGULAR;
        if (!av_packet_side_data_add(&e.stream->codecpar->coded_side_data,
                                     &e.stream->codecpar->nb_coded_side_data, AV_PKT_DATA_SPHERICAL,
                                     sph, sphSize, 0)) {
            av_free(sph);
            err = "cannot attach spherical metadata";
            return false;
        }
        size_t s3dSize = 0;
        AVStereo3D *s3d = av_stereo3d_alloc_size(&s3dSize);
        if (!s3d) {
            err = "cannot allocate stereo3d metadata";
            return false;
        }
        s3d->type = AV_STEREO3D_2D;
        if (!av_packet_side_data_add(&e.stream->codecpar->coded_side_data,
                                     &e.stream->codecpar->nb_coded_side_data, AV_PKT_DATA_STEREO3D,
                                     s3d, s3dSize, 0)) {
            av_free(s3d);
            err = "cannot attach stereo3d metadata";
            return false;
        }
    }

    if (p.audio_sample_rate > 0) {
        const AVCodec *aenc = avcodec_find_encoder(AV_CODEC_ID_AAC);
        if (!aenc) {
            err = "no AAC encoder in this FFmpeg build";
            return false;
        }
        e.actx = avcodec_alloc_context3(aenc);
        if (!e.actx) {
            err = "cannot allocate the AAC encoder context";
            return false;
        }
        e.actx->sample_fmt = AV_SAMPLE_FMT_FLTP; // FFmpeg's native aac encoder's only format
        e.actx->sample_rate = p.audio_sample_rate;
        av_channel_layout_default(&e.actx->ch_layout, p.audio_channels);
        e.actx->bit_rate = p.audio_bitrate_kbps * 1000;
        e.actx->time_base = AVRational{1, p.audio_sample_rate};
        if (e.fmt->oformat->flags & AVFMT_GLOBALHEADER)
            e.actx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        if ((ret = avcodec_open2(e.actx, aenc, nullptr)) < 0) {
            err = avErr("open AAC encoder", ret);
            return false;
        }
        e.astream = avformat_new_stream(e.fmt, nullptr);
        if (!e.astream) {
            err = "cannot add the audio stream";
            return false;
        }
        if ((ret = avcodec_parameters_from_context(e.astream->codecpar, e.actx)) < 0) {
            err = avErr("set the audio stream's parameters", ret);
            return false;
        }
        e.astream->time_base = e.actx->time_base;

        e.aframe = av_frame_alloc();
        if (!e.aframe) {
            err = "cannot allocate the audio frame";
            return false;
        }
        e.aframe->format = e.actx->sample_fmt;
        e.aframe->sample_rate = e.actx->sample_rate;
        if ((ret = av_channel_layout_copy(&e.aframe->ch_layout, &e.actx->ch_layout)) < 0) {
            err = avErr("set the audio frame's channels", ret);
            return false;
        }
        e.aframe->nb_samples = e.actx->frame_size > 0 ? e.actx->frame_size : 1024;
        if ((ret = av_frame_get_buffer(e.aframe, 0)) < 0) {
            err = avErr("allocate audio frame", ret);
            return false;
        }
    }

    if (!(e.fmt->oformat->flags & AVFMT_NOFILE)) {
        if ((ret = avio_open(&e.fmt->pb, p.out_path.c_str(), AVIO_FLAG_WRITE)) < 0) {
            err = avErr("open output " + p.out_path, ret);
            return false;
        }
        e.fileOpened = true;
    }
    if ((ret = avformat_write_header(e.fmt, nullptr)) < 0) {
        err = avErr("write output header", ret);
        return false;
    }

    const AVPixelFormat frameFormat = e.tenBit ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12;
    e.frame = av_frame_alloc();
    if (!e.frame) {
        err = "cannot allocate the video frame";
        return false;
    }
    e.frame->format = frameFormat;
    e.frame->width = p.out_w;
    e.frame->height = p.out_h;
    if ((ret = av_frame_get_buffer(e.frame, 0)) < 0) {
        err = avErr("allocate the video frame", ret);
        return false;
    }
    e.pkt = av_packet_alloc();
    if (!e.pkt) {
        err = "cannot allocate the packet";
        return false;
    }
    e.toYuv = sws_getContext(p.out_w, p.out_h, AV_PIX_FMT_RGBA, p.out_w, p.out_h, frameFormat,
                             SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!e.toYuv) {
        err = "cannot create the RGBA->YUV scaler";
        return false;
    }
    // swscale's RGB->YUV default is BT.601; make it BT.709 limited range.
    const int *bt709 = sws_getCoefficients(SWS_CS_ITU709);
    sws_setColorspaceDetails(e.toYuv, bt709, 1, bt709, 0, 0, 1 << 16, 1 << 16);
    return true;
}

// Send `frame` (nullptr => flush) to `ctx` and mux every packet it yields
// into `stream`. Shared by the video and the audio stream.
bool drainTo(Encoder &e, AVCodecContext *ctx, AVStream *stream, AVFrame *frame, std::string &err)
{
    int ret = avcodec_send_frame(ctx, frame);
    if (ret < 0) {
        err = avErr("avcodec_send_frame", ret);
        return false;
    }
    while (ret >= 0) {
        ret = avcodec_receive_packet(ctx, e.pkt);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
            break;
        if (ret < 0) {
            err = avErr("avcodec_receive_packet", ret);
            return false;
        }
        // Every video frame is one tick of the 1/fps time base, but not every
        // encoder carries the frame's duration over (hevc_nvenc / h264_nvenc
        // leave it 0). Without one the MP4 muxer gives the last sample no
        // length and the stream ends a frame early.
        if (ctx->codec_type == AVMEDIA_TYPE_VIDEO && e.pkt->duration <= 0)
            e.pkt->duration = 1;
        av_packet_rescale_ts(e.pkt, ctx->time_base, stream->time_base);
        e.pkt->stream_index = stream->index;
        // A packet the muxer refuses (a timestamp out of order, the disk)
        // would be a frame missing from a file that says it's complete.
        ret = av_interleaved_write_frame(e.fmt, e.pkt);
        av_packet_unref(e.pkt);
        if (ret < 0) {
            e.writeFailed = true;
            err = avErr("write to the output file", ret);
            return false;
        }
    }
    return true;
}

// Send `frame` (nullptr => flush) to the video encoder. When it wants
// hardware surfaces the NV12 / P010 frame is uploaded into `e.hw` first.
bool drainEncoder(Encoder &e, AVFrame *frame, std::string &err)
{
    e.encoderFailed = true; // until it's done
    if (frame && e.hw) {
        av_frame_unref(e.hw);
        int ret = av_hwframe_get_buffer(e.hwFrames, e.hw, 0);
        if (ret < 0) {
            err = avErr("allocate hardware frame", ret);
            return false;
        }
        if ((ret = av_hwframe_transfer_data(e.hw, frame, 0)) < 0) {
            err = avErr("upload frame to the GPU", ret);
            return false;
        }
        av_frame_copy_props(e.hw, frame);
        frame = e.hw;
    }
    if (!drainTo(e, e.ctx, e.stream, frame, err)) {
        if (e.writeFailed)
            e.encoderFailed = false; // it encoded; the file didn't take it
        return false;
    }
    e.encoderFailed = false;
    return true;
}

} // namespace

// --- FlattenWriter ---------------------------------------------------------

struct FlattenWriter::Impl {
    FlattenConfig cfg;
    Encoder enc;
    bool opened = false;
    int64_t written = 0;           // shared across every input -> continuous output PTS
    std::vector<uint8_t> flatRgba; // reused across inputs (output-sized)
    // Audio: interleaved PCM not yet a whole AAC frame, and the running
    // sample count (fed, and encoded -> the next audio frame's PTS).
    std::vector<float> audioPending;
    int64_t audioFed = 0;
    int64_t audioEncoded = 0;
    FrameHook hook;
    std::string tenBitWhy; // openEncoder's
    bool finished = false; // finish() wrote the trailer and closed the file

    // Close the encoder and the file; the file goes too unless finish()
    // completed it: an MP4 without its trailer doesn't play.
    void close()
    {
        const bool remove = enc.fileOpened && !finished;
        closeEncoder(enc);
        enc.fileOpened = false;
        if (remove)
            std::remove(cfg.out_path.c_str());
    }

    // The frame about to be filled, made writable (the encoder can still
    // hold a reference to its last buffer).
    bool writableFrame(AVFrame *f, std::string &err)
    {
        const int ret = av_frame_make_writable(f);
        if (ret < 0) {
            err = avErr("make the frame writable", ret);
            return false;
        }
        return true;
    }

    // Run the hook on the frame about to be encoded, then encode it at the
    // next shared PTS.
    bool encodeCurrent(std::string &err)
    {
        AVFrame *f = enc.frame;
        if (hook &&
            !hook(written, f->data[0], f->linesize[0], f->data[1], f->linesize[1], enc.tenBit, err))
            return false;
        f->pts = written;
        // One tick of the encoder's 1/fps time base. The encoder passes it
        // on to the packet; without it the MP4 muxer takes each sample's
        // length from the next one's DTS, gives the last sample none, and
        // the stream (and its edit list) ends one frame early.
        f->duration = 1;
        if (!drainEncoder(enc, f, err))
            return false;
        ++written;
        return true;
    }

    // Shared checks of the add*Frame calls.
    bool checkAdd(const char *what, int w, int h, std::string &err) const
    {
        if (!opened) {
            err = std::string("FlattenWriter::") + what + " before open()";
            return false;
        }
        if (w != cfg.out_w || h != cfg.out_h) {
            err = std::string(what) + " size does not match the FlattenConfig output size";
            return false;
        }
        return true;
    }

    // Encode `frames` frames from the front of audioPending (<= one AAC frame).
    bool encodeAudioFrame(int frames, std::string &err);
};

bool FlattenWriter::Impl::encodeAudioFrame(int frames, std::string &err)
{
    AVFrame *f = enc.aframe;
    if (!writableFrame(f, err))
        return false;
    const int ch = cfg.audio_channels;
    f->nb_samples = frames;
    for (int c = 0; c < ch; ++c) {
        float *plane = reinterpret_cast<float *>(f->data[c]);
        for (int i = 0; i < frames; ++i)
            plane[i] = audioPending[static_cast<size_t>(i) * ch + c];
    }
    f->pts = audioEncoded;
    audioEncoded += frames;
    audioPending.erase(audioPending.begin(),
                       audioPending.begin() + static_cast<ptrdiff_t>(frames) * ch);
    return drainTo(enc, enc.actx, enc.astream, f, err);
}

FlattenWriter::FlattenWriter()
    : d(std::make_unique<Impl>())
{
}

FlattenWriter::~FlattenWriter()
{
    if (d)
        d->close();
}

bool FlattenWriter::open(const FlattenConfig &cfg, std::string &err)
{
    d->cfg = cfg;
    d->tenBitWhy.clear();
    d->finished = false;
    if (!openEncoder(d->cfg, d->enc, d->tenBitWhy, err)) {
        d->close();
        return false;
    }
    d->flatRgba.clear();
    d->opened = true;
    return true;
}

bool FlattenWriter::encodeFrame(const uint8_t *eqRgba, int eqW, int eqH, const ReframeView &view,
                                std::string &err)
{
    d->flatRgba.resize(static_cast<size_t>(d->cfg.out_w) * d->cfg.out_h * 4);
    RenderRectilinear(eqRgba, eqW, eqH, d->flatRgba.data(), d->cfg.out_w, d->cfg.out_h, view);
    return encodeRgba(err);
}

bool FlattenWriter::encodeRgba(std::string &err)
{
    if (!d->writableFrame(d->enc.frame, err))
        return false;
    const uint8_t *src[1] = {d->flatRgba.data()};
    int srcStride[1] = {d->cfg.out_w * 4};
    const int ret = sws_scale(d->enc.toYuv, src, srcStride, 0, d->cfg.out_h, d->enc.frame->data,
                              d->enc.frame->linesize);
    if (ret <= 0) {
        err = ret < 0 ? avErr("convert the frame to YUV", ret) : "convert the frame to YUV";
        return false;
    }
    return d->encodeCurrent(err);
}

bool FlattenWriter::addEquirectFrame(const uint8_t *eqRgba, int eqW, int eqH,
                                     const view::Pose *pose, const float stab[9],
                                     const color::Grade *colorGrade, std::string &err)
{
    if (!d->opened) {
        err = "FlattenWriter::addEquirectFrame before open()";
        return false;
    }
    ReframeView view{};
    view.aspect = static_cast<float>(d->cfg.out_w) / static_cast<float>(d->cfg.out_h);
    if (pose)
        view.pose = *pose;
    if (stab) {
        for (int i = 0; i < 9; ++i)
            view.stab[i] = stab[i];
    }
    if (colorGrade)
        view.colorGrade = *colorGrade;
    return encodeFrame(eqRgba, eqW, eqH, view, err);
}

bool FlattenWriter::addEquirectPanes(const uint8_t *eqRgba, int eqW, int eqH,
                                     const std::vector<PaneView> &panes, uint32_t fillRgba,
                                     const float stab[9], const color::Grade *colorGrade,
                                     std::string &err)
{
    if (!d->opened) {
        err = "FlattenWriter::addEquirectPanes before open()";
        return false;
    }
    ReframeView view{};
    if (stab)
        std::copy(stab, stab + 9, view.stab);
    if (colorGrade)
        view.colorGrade = *colorGrade;
    d->flatRgba.resize(static_cast<size_t>(d->cfg.out_w) * d->cfg.out_h * 4);
    RenderRectilinearPanes(eqRgba, eqW, eqH, d->flatRgba.data(), d->cfg.out_w, d->cfg.out_h, panes,
                           fillRgba, view);
    return encodeRgba(err);
}

bool FlattenWriter::addSphericalEquirectFrame(const uint8_t *eqRgba, int eqW, int eqH,
                                              const float stab[9], const color::Grade *colorGrade,
                                              std::string &err)
{
    if (!d->opened) {
        err = "FlattenWriter::addSphericalEquirectFrame before open()";
        return false;
    }
    d->flatRgba.resize(static_cast<size_t>(d->cfg.out_w) * d->cfg.out_h * 4);
    RenderEquirect(eqRgba, eqW, eqH, d->flatRgba.data(), d->cfg.out_w, d->cfg.out_h, stab,
                   colorGrade);
    return encodeRgba(err);
}

bool FlattenWriter::addNv12Frame(const uint8_t *nv12, int w, int h, std::string &err)
{
    if (!d->checkAdd("addNv12Frame", w, h, err))
        return false;

    AVFrame *f = d->enc.frame;
    if (!d->writableFrame(f, err))
        return false;
    const uint8_t *srcY = nv12;
    const uint8_t *srcUV = nv12 + static_cast<size_t>(w) * h;
    // Rows of w bytes: h luma, h/2 interleaved chroma. Into a 10-bit file
    // each byte is widened exactly (code x4): the content stays 8-bit.
    const auto copyPlane = [&](uint8_t *dst, int stride, const uint8_t *src, int rows) {
        for (int y = 0; y < rows; ++y) {
            const uint8_t *s = src + static_cast<size_t>(y) * w;
            uint8_t *row = dst + static_cast<ptrdiff_t>(y) * stride;
            if (!d->enc.tenBit) {
                std::memcpy(row, s, w);
                continue;
            }
            auto *r16 = reinterpret_cast<uint16_t *>(row);
            for (int x = 0; x < w; ++x)
                r16[x] = static_cast<uint16_t>(s[x] << 8);
        }
    };
    copyPlane(f->data[0], f->linesize[0], srcY, h);
    copyPlane(f->data[1], f->linesize[1], srcUV, h / 2);
    return d->encodeCurrent(err);
}

bool FlattenWriter::addP010Frame(const uint8_t *p010, int w, int h, std::string &err)
{
    if (!d->checkAdd("addP010Frame", w, h, err))
        return false;
    if (!d->enc.tenBit) {
        err = "addP010Frame into an 8-bit encoder (FlattenWriter::tenBit() is false)";
        return false;
    }
    AVFrame *f = d->enc.frame;
    if (!d->writableFrame(f, err))
        return false;
    const size_t rowBytes = static_cast<size_t>(w) * 2;
    const uint8_t *srcUV = p010 + rowBytes * h;
    for (int y = 0; y < h; ++y)
        std::memcpy(f->data[0] + static_cast<ptrdiff_t>(y) * f->linesize[0], p010 + rowBytes * y,
                    rowBytes);
    for (int y = 0; y < h / 2; ++y)
        std::memcpy(f->data[1] + static_cast<ptrdiff_t>(y) * f->linesize[1], srcUV + rowBytes * y,
                    rowBytes);
    return d->encodeCurrent(err);
}

bool FlattenWriter::tenBit() const { return d->enc.tenBit; }

const std::string &FlattenWriter::tenBitFallback() const { return d->tenBitWhy; }

bool FlattenWriter::encoderFailed() const { return d->enc.encoderFailed; }

int FlattenWriter::constantQp() const { return d->enc.constantQp; }

bool FlattenWriter::addAudio(const float *interleaved, int64_t frames, std::string &err)
{
    if (!d->opened || !d->enc.actx) {
        err = "FlattenWriter::addAudio without an open audio stream";
        return false;
    }
    if (frames <= 0)
        return true;
    const int ch = d->cfg.audio_channels;
    d->audioPending.insert(d->audioPending.end(), interleaved, interleaved + frames * ch);
    d->audioFed += frames;
    const int frameSize = d->enc.actx->frame_size > 0 ? d->enc.actx->frame_size : 1024;
    while (d->audioPending.size() >= static_cast<size_t>(frameSize) * ch) {
        if (!d->encodeAudioFrame(frameSize, err))
            return false;
    }
    return true;
}

int64_t FlattenWriter::audioFramesWritten() const { return d->audioFed; }

void FlattenWriter::setFrameHook(FrameHook hook) { d->hook = std::move(hook); }

int64_t FlattenWriter::finish(std::string &err)
{
    if (!d->opened) {
        err = "FlattenWriter::finish before open()";
        return -1;
    }
    if (!drainEncoder(d->enc, nullptr, err)) // flush encoder
        return -1;
    if (d->enc.actx) {
        // The tail (< one AAC frame): pad it to a whole frame unless the
        // encoder takes a short last frame (FFmpeg's aac does).
        const int ch = d->cfg.audio_channels;
        int tail = static_cast<int>(d->audioPending.size() / ch);
        if (tail > 0) {
            const int frameSize = d->enc.actx->frame_size > 0 ? d->enc.actx->frame_size : 1024;
            if (!(d->enc.actx->codec->capabilities & AV_CODEC_CAP_SMALL_LAST_FRAME)) {
                d->audioPending.resize(static_cast<size_t>(frameSize) * ch, 0.0f);
                tail = frameSize;
            }
            if (!d->encodeAudioFrame(tail, err))
                return -1;
        }
        if (!drainTo(d->enc, d->enc.actx, d->enc.astream, nullptr, err))
            return -1;
    }
    int ret = av_write_trailer(d->enc.fmt);
    if (ret < 0) {
        err = avErr("write output trailer", ret);
        return -1;
    }
    // Closing flushes what AVIO still buffers: the end of the file can fail
    // here too.
    if (d->enc.fileOpened && (ret = avio_closep(&d->enc.fmt->pb)) < 0) {
        err = avErr("close the output file", ret);
        return -1;
    }
    if (d->cfg.spherical && d->enc.fileOpened && !injectSphericalV1(d->cfg.out_path, err))
        return -1;
    d->finished = true;
    d->opened = false;
    return d->written;
}

} // namespace exportpipe
