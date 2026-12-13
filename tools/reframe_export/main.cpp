// Render an authored reframe path over a trimmed range of an Insta360 .insv
// to a flat rectilinear H.264/H.265 file that plays in any normal video
// player.
//
// Open the clip with stitch::NativeStitchSource (trailer calibration ->
// Vulkan video decode -> Vulkan compute stitch), read the trimmed range frame
// by frame, and reproject each frame at its baked pose (on the GPU when it
// can, else the CPU) into exportpipe::FlattenWriter -> the hardware encoder
// (NVENC, Vulkan video or VAAPI, whichever this machine can run). No
// intermediate file.
//
// The --keys file stands in for a clip's ReframeTrack: it is loaded into a real
// ReframeTrack and sampled with the same ReframeTrack::sample() the viewport
// uses, one pose per output frame.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numbers>
#include <sstream>
#include <optional>
#include <string>
#include <vector>

#include <ClipMetadata.h>       // camera::ReadClipImu (--stab), camera::ClipAudioParts (--audio)
#include <NativeStitchSource.h> // stitch::NativeStitchSource, stitch::Frame, stitch::PreviewStitchConfig
#include <ProbeClip.h>          // stitch::ProbeClip
#include <orbis-core/audio/AudioDemux.h>
#include <orbis-core/audio/AudioMixer.h>
#include <orbis-core/stab/GyroStabilizer.h>

#include "FlatVideoReader.h" // exportpipe::FlatVideoReader::probe (--inset)
#include "InsetCompositor.h" // exportpipe::InsetCompositor (--inset)
#include "OutputSettings.h"  // OutputSettings::kH264MaxWidth
#include "PaneLayout.h"      // pane::rects (--split)
#include "ReframeFlatten.h"  // exportpipe::FlattenWriter
#include "ReframeRenderer.h" // exportpipe::PaneView (--split on the CPU path)
#include "ReframeTrack.h"

namespace {

constexpr double kDegToRad = std::numbers::pi / 180.0;

[[noreturn]] void die(const std::string &what)
{
    std::fprintf(stderr, "error: %s\n", what.c_str());
    std::exit(1);
}

struct Args {
    std::string input;
    std::string output;
    int64_t trimInMs = 0;
    int64_t trimOutMs = -1; // -1 = clip end
    std::string keysPath;
    int outW = 1920;
    int outH = 1080;
    double fps = 0.0; // 0 = source fps
    bool h265 = true;
    bool tenBit = false;
    bool equirect = false;
    std::string stabMode = "off"; // off | lean | horizon | direction
    bool audio = false;
    int audioStream = -1; // -1 = default, -2 = all, >= 0 = stream ordinal
    int audioBitrateKbps = 192;
    int64_t bitrateKbps = 40000;
    int stitchW = 0; // equirect intermediate width (0 => auto)
    int stitchH = 0;
    std::optional<stitch::PreviewStitchConfig::LensGuard> lensGuard; // unset => auto from clip
    stitch::PreviewStitchConfig::Method method =
        stitch::PreviewStitchConfig::Method::New; // as a new clip's
    bool seamColourBlend = true;                  // with the new stitcher
    bool seamFlow = true;                         // likewise
    double staticYawDeg = 0.0;
    double staticPitchDeg = 0.0;
    double staticRollDeg = 0.0;
    double staticFovDeg = view::Pose{}.fov / kDegToRad; // diagonal
    // The static view's distortion (view::Pose), < 0 = automatic.
    double distortion = view::kAutoDistortion;
    double natural = 0.0; // and its Natural (view::Pose::panini), 0..1
    double fisheye = 0.0; // and its Fisheye (view::Pose::fisheye), 0..2
    // Colour panel grade, applied to the whole export. See
    // ClipItem::ColorGrade for the ranges/units.
    float exposureEv = 0.0f;
    float contrast = 0.0f;
    float saturation = 0.0f;
    float temperature = 0.0f;
    std::string lutPath;        // a .cube 3D LUT, applied before the four above
    float lutStrength = 100.0f; // percent
    std::optional<fx::Vignette> vignette;
    std::optional<fx::Grain> grain;
    std::optional<fx::Sharpen> sharpen;
    std::string look;            // a built-in look's id or a .cube file
    float lookStrength = 100.0f; // percent
    // One flat-video overlay, composited like the app's export does.
    std::string insetPath;
    int64_t insetStartMs = 0; // on the output timeline (0 = the in-point)
    inset::Look insetLook;
    inset::Frame insetFrame;
    // Split screen, as a clip's ClipItem::split: pane 1 is --keys / the
    // static pose, panes 2-4 their --pane-keys, else Fill panes' angles.
    pane::Split split;
    std::string paneKeys[pane::kMaxPanes]; // [0] unused
};

bool parseWxH(const std::string &s, int &w, int &h)
{
    const auto x = s.find('x');
    if (x == std::string::npos)
        return false;
    w = std::atoi(s.substr(0, x).c_str());
    h = std::atoi(s.substr(x + 1).c_str());
    return w > 0 && h > 0;
}

const char kUsage[] =
    "usage: reframe_export <clip.insv> <out.mp4> [options]\n"
    "  --trim-in MS           start of the exported range (default 0)\n"
    "  --trim-out MS          end of the exported range (default: clip end)\n"
    "  --keys FILE            reframe keyframes; lines of: time_ms yaw_rad pitch_rad fov_rad\n"
    "                        [roll_rad] [distortion] [natural] [fisheye] (fov: the\n"
    "                        diagonal; '#' comments allowed; times are clip-absolute;\n"
    "                        roll default 0, distortion 0..2, default automatic;\n"
    "                        natural 0..1, fisheye 0..2, default 0)\n"
    "  --size WxH             output resolution (default 1920x1080)\n"
    "  --fps N                output frame rate (default: source fps)\n"
    "  --codec h264|h265     output codec (default h265)\n"
    "  --bit-depth 8|10      10 = HEVC Main 10 from P010 (h265 only; default 8)\n"
    "  --equirect            360 equirectangular output (2:1, Spherical V1+V2 metadata)\n"
    "  --stab MODE           stabilization: off | lean | horizon | direction (default off)\n"
    "  --audio               include clip audio (48 kHz stereo AAC across all parts)\n"
    "  --audio-stream S      audio stream ordinal (0, 1, ...), 'default', or 'all'\n"
    "                        (implies --audio; default: container default stream)\n"
    "  --audio-bitrate KBPS  AAC audio bitrate in kbps (default 192)\n"
    "  --bitrate KBPS        output bitrate (default 40000)\n"
    "  --stitch-size WxH     equirect intermediate resolution, 2:1 (default: the full\n"
    "                        source sphere, at least 2*outW)\n"
    "  --lens-guard G        auto | none | standard | premium (default auto: from clip)\n"
    "  --depth-seam          the old stitcher with its depth-aware seam\n"
    "  --no-depth-seam       the old stitcher at infinity (a fixed seam)\n"
    "  --new-stitcher        the new stitcher (experimental; the default)\n"
    "  --no-seam-colour-blend  the new stitcher without its seam colour blend\n"
    "  --no-seam-flow        the new stitcher without its seam flow\n"
    "  --yaw DEG --pitch DEG --roll DEG --fov DEG   static pose when --keys is absent\n"
    "                        (fov: the diagonal, corner to corner; default 114.85)\n"
    "  --distortion D|auto   the static pose's projection, 0 rectilinear .. 1\n"
    "                        stereographic .. 2 the globe's orthographic end\n"
    "                        (default auto: follows the fov)\n"
    "  --natural P           the static pose's Natural, the Panini amount 0..1\n"
    "                        (default 0; does nothing at distortion 0)\n"
    "  --fisheye F           the static pose's Fisheye 0..2: 1 the equidistant\n"
    "                        fisheye, 2 the mirror ball (default 0)\n"
    "  --exposure EV --contrast PCT --saturation PCT --temperature PCT\n"
    "                        colour grade (all default 0 = neutral)\n"
    "  --lut FILE.cube        a 3D LUT applied before the grade (e.g. a log-to-Rec.709 one)\n"
    "  --lut-strength PCT     how much of the LUT (default 100)\n"
    "  --look ID|FILE.cube    a colour look after the grade: a built-in one by id\n"
    "                        (bw, deep-sky, teal-orange, faded) or a 3D LUT file\n"
    "                        (fx::Look)\n"
    "  --look-strength PCT    how much of the look (default 100)\n"
    "  --sharpen A,R,T        sharpen after the grade (and look): amount 0..200,\n"
    "                        radius 50..300 (100 = 1 px at 1080 lines), threshold\n"
    "                        0..20 % of white (fx::Sharpen)\n"
    "  --vignette A,S,F       a vignette after the grade: amount -100..100 (negative\n"
    "                        darkens), size and softness 0..100 (fx::Vignette)\n"
    "  --grain A,S,C          film grain after the grade (and vignette): amount 0..100,\n"
    "                        size 50..300 (100 = 1 px at 1080 lines), colour 0..100\n"
    "                        (fx::Grain); new every output frame\n"
    "  --inset FILE[:START_MS]  a flat video overlaid from START_MS of the output\n"
    "  --inset-look CX,CY,W,OPACITY    its centre / width (fractions) and opacity\n"
    "  --inset-frame RADIUS,BORDER,RRGGBB  corner radius, border width (fractions)\n"
    "  --split L              split screen: side | stacked | grid (default: one picture)\n"
    "  --gap PCT              the divider between the panes, % of the output height\n"
    "                        (default 0.4)\n"
    "  --gap-color RRGGBB     its colour (default 000000)\n"
    "  --pane-keys N FILE     keyframes of pane N (2-4), as --keys; a pane without\n"
    "                        them looks the way Fill panes sets it, from pane 1's view\n";

Args parseArgs(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            std::fputs(kUsage, stdout);
            std::exit(0);
        }
    if (argc < 3) {
        std::fputs(kUsage, stderr);
        std::exit(2);
    }
    Args a;
    a.input = argv[1];
    a.output = argv[2];
    for (int i = 3; i < argc; ++i) {
        const std::string k = argv[i];
        auto next = [&](const char *name) -> std::string {
            if (i + 1 >= argc)
                die(std::string("missing value for ") + name);
            return argv[++i];
        };
        if (k == "--trim-in")
            a.trimInMs = std::atoll(next("--trim-in").c_str());
        else if (k == "--trim-out")
            a.trimOutMs = std::atoll(next("--trim-out").c_str());
        else if (k == "--keys")
            a.keysPath = next("--keys");
        else if (k == "--size") {
            if (!parseWxH(next("--size"), a.outW, a.outH))
                die("bad --size (want WxH)");
        } else if (k == "--fps")
            a.fps = std::atof(next("--fps").c_str());
        else if (k == "--codec") {
            const std::string c = next("--codec");
            if (c == "h264")
                a.h265 = false;
            else if (c == "h265")
                a.h265 = true;
            else
                die("bad --codec (want h264 or h265)");
        } else if (k == "--bit-depth") {
            const std::string b = next("--bit-depth");
            if (b == "8")
                a.tenBit = false;
            else if (b == "10")
                a.tenBit = true;
            else
                die("bad --bit-depth (want 8 or 10)");
        } else if (k == "--equirect")
            a.equirect = true;
        else if (k == "--stab")
            a.stabMode = next("--stab");
        else if (k == "--audio")
            a.audio = true;
        else if (k == "--audio-stream") {
            const std::string s = next("--audio-stream");
            a.audio = true;
            if (s == "default")
                a.audioStream = -1;
            else if (s == "all")
                a.audioStream = -2;
            else {
                if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos)
                    die("bad --audio-stream (want non-negative integer, 'default' or 'all')");
                a.audioStream = std::atoi(s.c_str());
            }
        } else if (k == "--audio-bitrate") {
            a.audioBitrateKbps = std::atoi(next("--audio-bitrate").c_str());
            if (a.audioBitrateKbps <= 0)
                die("bad --audio-bitrate (want positive kbps)");
        } else if (k == "--bitrate")
            a.bitrateKbps = std::atoll(next("--bitrate").c_str());
        else if (k == "--depth-seam")
            a.method = stitch::PreviewStitchConfig::Method::DepthSeam;
        else if (k == "--no-depth-seam")
            a.method = stitch::PreviewStitchConfig::Method::FixedSeam;
        else if (k == "--new-stitcher")
            a.method = stitch::PreviewStitchConfig::Method::New;
        else if (k == "--no-seam-colour-blend")
            a.seamColourBlend = false;
        else if (k == "--no-seam-flow")
            a.seamFlow = false;
        else if (k == "--lens-guard") {
            const std::string g = next("--lens-guard");
            if (g == "auto")
                a.lensGuard.reset();
            else if (g == "none")
                a.lensGuard = stitch::PreviewStitchConfig::LensGuard::None;
            else if (g == "standard")
                a.lensGuard = stitch::PreviewStitchConfig::LensGuard::Standard;
            else if (g == "premium")
                a.lensGuard = stitch::PreviewStitchConfig::LensGuard::Premium;
            else
                die("bad --lens-guard (want auto, none, standard or premium)");
        } else if (k == "--stitch-size") {
            if (!parseWxH(next("--stitch-size"), a.stitchW, a.stitchH))
                die("bad --stitch-size (want WxH)");
        } else if (k == "--yaw")
            a.staticYawDeg = std::atof(next("--yaw").c_str());
        else if (k == "--pitch")
            a.staticPitchDeg = std::atof(next("--pitch").c_str());
        else if (k == "--roll")
            a.staticRollDeg = std::atof(next("--roll").c_str());
        else if (k == "--fov")
            a.staticFovDeg = std::atof(next("--fov").c_str());
        else if (k == "--distortion") {
            const std::string d = next("--distortion");
            a.distortion =
                d == "auto" ? view::kAutoDistortion
                            : std::clamp(std::atof(d.c_str()), 0.0, double(view::kMaxDistortion));
        } else if (k == "--natural")
            a.natural = std::clamp(std::atof(next("--natural").c_str()), 0.0, 1.0);
        else if (k == "--fisheye")
            a.fisheye =
                std::clamp(std::atof(next("--fisheye").c_str()), 0.0, double(view::kMaxFisheye));
        else if (k == "--exposure")
            a.exposureEv = static_cast<float>(std::atof(next("--exposure").c_str()));
        else if (k == "--contrast")
            a.contrast = static_cast<float>(std::atof(next("--contrast").c_str()));
        else if (k == "--saturation")
            a.saturation = static_cast<float>(std::atof(next("--saturation").c_str()));
        else if (k == "--temperature")
            a.temperature = static_cast<float>(std::atof(next("--temperature").c_str()));
        else if (k == "--lut")
            a.lutPath = next("--lut");
        else if (k == "--lut-strength")
            a.lutStrength = static_cast<float>(std::atof(next("--lut-strength").c_str()));
        else if (k == "--look")
            a.look = next("--look");
        else if (k == "--look-strength")
            a.lookStrength = static_cast<float>(std::atof(next("--look-strength").c_str()));
        else if (k == "--vignette") {
            fx::Vignette v;
            if (std::sscanf(next("--vignette").c_str(), "%f,%f,%f", &v.amount, &v.size,
                            &v.softness) != 3)
                die("bad --vignette (want AMOUNT,SIZE,SOFTNESS)");
            v.clamp();
            a.vignette = v;
        } else if (k == "--sharpen") {
            fx::Sharpen s;
            if (std::sscanf(next("--sharpen").c_str(), "%f,%f,%f", &s.amount, &s.radius,
                            &s.threshold) != 3)
                die("bad --sharpen (want AMOUNT,RADIUS,THRESHOLD)");
            s.clamp();
            a.sharpen = s;
        } else if (k == "--grain") {
            fx::Grain g;
            if (std::sscanf(next("--grain").c_str(), "%f,%f,%f", &g.amount, &g.size, &g.colour) !=
                3)
                die("bad --grain (want AMOUNT,SIZE,COLOUR)");
            g.clamp();
            a.grain = g;
        } else if (k == "--inset") {
            a.insetPath = next("--inset");
            const auto colon = a.insetPath.rfind(':');
            if (colon != std::string::npos && colon + 1 < a.insetPath.size() &&
                a.insetPath.find_first_not_of("0123456789", colon + 1) == std::string::npos) {
                a.insetStartMs = std::atoll(a.insetPath.c_str() + colon + 1);
                a.insetPath.erase(colon);
            }
        } else if (k == "--inset-look") {
            float v[4];
            if (std::sscanf(next("--inset-look").c_str(), "%f,%f,%f,%f", &v[0], &v[1], &v[2],
                            &v[3]) != 4)
                die("bad --inset-look (want CX,CY,W,OPACITY)");
            a.insetLook = inset::Look{v[0], v[1], v[2], v[3]}.clamped();
        } else if (k == "--inset-frame") {
            float r, b;
            unsigned rgb = 0xffffff;
            if (std::sscanf(next("--inset-frame").c_str(), "%f,%f,%x", &r, &b, &rgb) < 2)
                die("bad --inset-frame (want RADIUS,BORDER[,RRGGBB])");
            a.insetFrame.cornerRadius = r;
            a.insetFrame.borderWidth = b;
            a.insetFrame.borderRgb = rgb;
            a.insetFrame = a.insetFrame.clamped();
        } else if (k == "--split") {
            const std::string l = next("--split");
            a.split.layout = l == "side"      ? pane::Layout::SideBySide
                             : l == "stacked" ? pane::Layout::Stacked
                             : l == "grid"    ? pane::Layout::Grid
                                              : (die("bad --split (want side, stacked or grid)"),
                                                 pane::Layout::Single);
        } else if (k == "--gap")
            a.split.gap = static_cast<float>(std::atof(next("--gap").c_str()) / 100.0);
        else if (k == "--gap-color")
            a.split.gapRgb =
                static_cast<uint32_t>(std::strtoul(next("--gap-color").c_str(), nullptr, 16));
        else if (k == "--pane-keys") {
            const int n = std::atoi(next("--pane-keys").c_str());
            if (n < 2 || n > pane::kMaxPanes)
                die("bad --pane-keys pane (want 2-4)");
            a.paneKeys[n - 1] = next("--pane-keys");
        } else
            die("unknown option: " + k);
    }
    if (a.tenBit && !a.h265)
        die("--bit-depth 10 needs --codec h265");
    if (a.outW > OutputSettings::kH264MaxWidth && !a.h265)
        die("width above 4096 needs --codec h265");
    if (a.equirect && a.outW != a.outH * 2)
        die("--equirect needs a 2:1 --size (e.g. 5760x2880)");
    a.split = a.split.clamped();
    for (int n = a.split.count(); n < pane::kMaxPanes; ++n)
        if (!a.paneKeys[n].empty())
            die("--pane-keys " + std::to_string(n + 1) + " without a --split that has that pane");
    return a;
}

ReframeTrack loadKeys(const std::string &path, qint64 frameDurMs)
{
    ReframeTrack track;
    std::ifstream in(path);
    if (!in)
        die("cannot open --keys file: " + path);
    std::string line;
    int lineno = 0;
    while (std::getline(in, line)) {
        ++lineno;
        const auto hash = line.find('#');
        if (hash != std::string::npos)
            line.erase(hash);
        std::istringstream ls(line);
        long long tms;
        float yaw, pitch;
        double fov;
        if (!(ls >> tms >> yaw >> pitch >> fov)) {
            if (line.find_first_not_of(" \t\r\n") == std::string::npos)
                continue;
            die("bad --keys line " + std::to_string(lineno) + ": " + line);
        }
        float roll = 0.0f, distortion = view::kAutoDistortion, natural = 0.0f, fisheye = 0.0f;
        if (ls >> roll) // optional 5th to 8th columns
            if (ls >> distortion) {
                distortion = std::clamp(distortion, 0.0f, view::kMaxDistortion);
                if (ls >> natural) {
                    natural = std::clamp(natural, 0.0f, 1.0f);
                    if (ls >> fisheye)
                        fisheye = std::clamp(fisheye, 0.0f, view::kMaxFisheye);
                }
            }
        track.upsert(static_cast<qint64>(tms),
                     ReframePose{yaw, pitch, roll, fov, distortion, natural, fisheye}, frameDurMs);
    }
    if (track.isEmpty())
        die("--keys file has no keyframes: " + path);
    return track;
}

} // namespace

int main(int argc, char **argv)
{
    const Args a = parseArgs(argc, argv);
    // The output file is replaced as the export starts: never one it reads.
    for (const std::string &in : {a.input, a.insetPath}) {
        std::error_code ec;
        if (!in.empty() && std::filesystem::equivalent(a.output, in, ec))
            die("the output " + a.output + " is the input " + in);
    }

    std::string err;
    stitch::ClipProbe probe;
    if (!stitch::ProbeClip(a.input, probe, err))
        die(err);

    const double fps = a.fps > 0.0 ? a.fps : (probe.fps > 0.0 ? probe.fps : 30.0);
    const int64_t trimIn = std::max<int64_t>(0, a.trimInMs);
    const int64_t trimOut =
        a.trimOutMs < 0 ? probe.duration_ms : std::min<int64_t>(a.trimOutMs, probe.duration_ms);
    if (trimOut - trimIn < 100)
        die("trimmed range shorter than 100 ms");

    int eqW = a.stitchW > 0
                  ? a.stitchW
                  : (a.equirect ? a.outW : stitch::ExportStitchWidth(probe.width, a.outW));
    eqW &= ~1;
    const int eqH = (a.stitchH > 0 ? a.stitchH : eqW / 2) & ~1;

    std::shared_ptr<orbiscore::GyroStabilizer> stab;
    if (a.stabMode != "off") {
        orbiscore::StabConfig scfg;
        if (a.stabMode == "lean")
            scfg = orbiscore::StabConfig::preset(orbiscore::StabMode::LeanFollow);
        else if (a.stabMode == "horizon")
            scfg = orbiscore::StabConfig::preset(orbiscore::StabMode::HorizonLock);
        else if (a.stabMode == "direction")
            scfg = orbiscore::StabConfig::preset(orbiscore::StabMode::DirectionLock);
        else
            die("bad --stab (want off, lean, horizon or direction)");
        const std::optional<orbiscore::ImuTrack> imu = camera::ReadClipImu(a.input);
        if (!imu)
            die("cannot read IMU for --stab");
        stab = std::make_shared<orbiscore::GyroStabilizer>();
        stab->build(*imu, scfg, 0.0);
        if (!stab->ready())
            die("stabilizer failed to build");
    }

    std::printf("source: %dx%d @ %.3f fps, %lld ms\n", probe.width, probe.height, probe.fps,
                static_cast<long long>(probe.duration_ms));
    std::printf("export: [%lld, %lld) ms -> %s  %dx%d %s%s @ %.3f fps (equirect %dx%d, stab %s)\n",
                static_cast<long long>(trimIn), static_cast<long long>(trimOut), a.output.c_str(),
                a.outW, a.outH, a.h265 ? "h265" : "h264", a.equirect ? " 360-equirect" : "", fps,
                eqW, eqH, a.stabMode.c_str());

    // Bake one pose per output frame from a real ReframeTrack.
    const qint64 frameDurMs = static_cast<qint64>(std::llround(1000.0 / fps));
    const int64_t frameCount =
        static_cast<int64_t>(std::llround((trimOut - trimIn) / 1000.0 * fps));

    std::vector<view::Pose> poses;
    poses.reserve(static_cast<size_t>(frameCount));
    if (!a.keysPath.empty()) {
        const ReframeTrack track = loadKeys(a.keysPath, frameDurMs);
        std::printf("keys:   %d from %s\n", track.count(), a.keysPath.c_str());
        for (int64_t i = 0; i < frameCount; ++i) {
            const qint64 tAbs = trimIn + static_cast<qint64>(std::llround(i * 1000.0 / fps));
            poses.push_back(track.sample(tAbs));
        }
    } else {
        std::printf("keys:   none (static yaw=%.1f pitch=%.1f roll=%.1f fov=%.1f deg)\n",
                    a.staticYawDeg, a.staticPitchDeg, a.staticRollDeg, a.staticFovDeg);
        poses = {{static_cast<float>(a.staticYawDeg * kDegToRad),
                  static_cast<float>(a.staticPitchDeg * kDegToRad),
                  static_cast<float>(a.staticRollDeg * kDegToRad), a.staticFovDeg * kDegToRad,
                  static_cast<float>(a.distortion), static_cast<float>(a.natural),
                  static_cast<float>(a.fisheye)}};
        const view::Lens lens = view::lens(poses[0], double(a.outW) / double(a.outH));
        std::printf("view:   distortion %.2f%s, natural %.2f, fisheye %.2f, %.2f deg up and "
                    "down\n",
                    lens.distortion, a.distortion < 0.0 ? " (auto)" : "", lens.panini, lens.fisheye,
                    lens.fovY / kDegToRad);
    }
    const int poseCount = static_cast<int>(poses.size());

    // --split: each pane's rectangle and its baked poses, pane 1's above.
    const std::vector<pane::Rect> rects =
        a.split.isSplit() ? pane::rects(a.split, a.outW, a.outH) : std::vector<pane::Rect>{};
    std::vector<std::vector<view::Pose>> panePoses(rects.size());
    for (size_t n = 1; n < rects.size(); ++n) {
        std::vector<view::Pose> &pp = panePoses[n];
        if (!a.paneKeys[n].empty()) {
            const ReframeTrack track = loadKeys(a.paneKeys[n], frameDurMs);
            std::printf("pane %zu: %d keys from %s\n", n + 1, track.count(), a.paneKeys[n].c_str());
            for (int64_t i = 0; i < frameCount; ++i) {
                const qint64 tAbs = trimIn + static_cast<qint64>(std::llround(i * 1000.0 / fps));
                pp.push_back(track.sample(tAbs));
            }
        } else { // Fill panes: turned from pane 1's first view, 90 degrees across
            view::Pose v = poses[0];
            v.yaw += pane::fillYawOffset(a.split.layout, static_cast<int>(n));
            v.fov = std::clamp(pane::fovFor(std::numbers::pi / 2, rects[n].aspect()), view::kMinFov,
                               view::maxFov(v));
            pp = {v};
            std::printf("pane %zu: fixed yaw=%.1f fov=%.1f deg\n", n + 1, v.yaw / kDegToRad,
                        v.fov / kDegToRad);
        }
    }
    if (!rects.empty())
        std::printf("split:  %s, %d panes, gap %.2f%% #%06x\n", pane::layoutName(a.split.layout),
                    static_cast<int>(rects.size()), a.split.gap * 100.0,
                    static_cast<unsigned>(a.split.gapRgb));
    const uint32_t fillRgba = ((a.split.gapRgb >> 16) & 0xFFu) | (a.split.gapRgb & 0xFF00u) |
                              ((a.split.gapRgb & 0xFFu) << 16) | 0xFF000000u;
    color::Grade grade;
    grade.adjust = {a.exposureEv, a.contrast, a.saturation, a.temperature};
    if (!a.lutPath.empty()) {
        std::string lutErr;
        grade.lut = color::loadCube(a.lutPath, &lutErr);
        if (!grade.lut) {
            std::fprintf(stderr, "error: %s: %s\n", a.lutPath.c_str(), lutErr.c_str());
            return 2;
        }
        grade.lutMix = std::clamp(a.lutStrength, 0.0f, 100.0f) / 100.0f;
        std::printf("lut:    %s (%d^3, %.0f%%)\n", a.lutPath.c_str(), grade.lut->size,
                    grade.lutMix * 100.0f);
    }
    if (a.vignette || a.grain || a.sharpen) {
        fx::ClipEffects e;
        e.vignette = a.vignette;
        e.grain = a.grain;
        e.sharpen = a.sharpen;
        grade.effects = e.render();
        if (a.sharpen)
            std::printf("sharpen: amount=%.0f%% radius=%.0f%% threshold=%.1f%%\n",
                        a.sharpen->amount, a.sharpen->radius, a.sharpen->threshold);
        if (a.vignette)
            std::printf("vignette: amount=%.0f%% size=%.0f%% softness=%.0f%%\n", a.vignette->amount,
                        a.vignette->size, a.vignette->softness);
        if (a.grain)
            std::printf("grain: amount=%.0f%% size=%.0f%% colour=%.0f%%\n", a.grain->amount,
                        a.grain->size, a.grain->colour);
    }
    if (!a.look.empty()) { // after the effects: setLook puts its values into them
        std::string lookErr;
        std::shared_ptr<const color::Lut3D> look = color::look::isPreset(a.look)
                                                       ? color::look::presetLut(a.look)
                                                       : color::loadCube(a.look, &lookErr);
        if (!look) {
            std::fprintf(stderr, "error: --look %s: %s\n", a.look.c_str(),
                         lookErr.empty() ? "not a built-in look or a .cube file" : lookErr.c_str());
            return 2;
        }
        grade.setLook(look, std::clamp(a.lookStrength, 0.0f, 100.0f) / 100.0f);
        std::printf("look:   %s (%d^3, %.0f%%)\n", a.look.c_str(), look->size,
                    grade.lookMix * 100.0f);
    }
    const color::Grade *colorGrade = &grade;
    if (a.exposureEv != 0.0f || a.contrast != 0.0f || a.saturation != 0.0f ||
        a.temperature != 0.0f) {
        std::printf(
            "colour: exposure=%.2fEV contrast=%.0f%% saturation=%.0f%% temperature=%.0f%%\n",
            a.exposureEv, a.contrast, a.saturation, a.temperature);
    }

    // --- open the native stitch source, seek to the in-point ---
    stitch::PreviewStitchConfig sc;
    sc.width = eqW;
    sc.height = eqH;
    sc.lensGuard = a.lensGuard.value_or(
        probe.lens_guards.forNewClip(stitch::PreviewStitchConfig::LensGuard::Premium));
    sc.method = a.method;
    sc.seamColourBlend = a.seamColourBlend;
    sc.seamFlow = a.seamFlow;
    auto src = std::make_unique<stitch::NativeStitchSource>();
    if (!src->Open(a.input, sc))
        die(src->GetLastError());
    if (!src->SeekTo(trimIn))
        die(src->GetLastError());
    if (stab && stab->ready()) {
        stitch::CaptureTiming ct;
        ct.readoutSec[0] = ct.readoutSec[1] = stab->readoutSec();
        ct.rotationAt = [stab](double tSec, double dtSec, float r[3]) {
            stab->bodyRotation(tSec, dtSec, r);
        };
        src->SetCaptureTiming(ct);
    }

    // --- reproject + NVENC encode, frame by frame ---
    constexpr int kAudioRate = 48000;
    constexpr int kAudioChannels = 2;
    constexpr int64_t kMixFramesPerMs = kAudioRate / 1000;

    exportpipe::FlattenConfig fc;
    fc.out_path = a.output;
    fc.out_w = a.outW;
    fc.out_h = a.outH;
    fc.fps = fps;
    fc.h265 = a.h265;
    fc.ten_bit = a.tenBit;
    fc.spherical = a.equirect;
    fc.bitrate_kbps = a.bitrateKbps;

    bool withAudio = false;
    orbiscore::AudioMixer mixer(kAudioRate, kAudioChannels);
    if (a.audio) {
        const std::vector<orbiscore::AudioPart> parts = camera::ClipAudioParts(a.input);
        const int nStreams =
            parts.empty() ? 0 : orbiscore::AudioDemux::countAudioStreams(parts[0].path);
        if (nStreams <= 0) {
            std::printf("audio:  none (clip has no audio streams)\n");
        } else {
            if (a.audioStream >= nStreams)
                die("--audio-stream " + std::to_string(a.audioStream) + " out of range (clip has " +
                    std::to_string(nStreams) + " audio stream(s))");
            std::vector<orbiscore::MixClip> clips;
            auto addStream = [&](int stream) {
                orbiscore::MixClip m;
                m.parts = parts;
                m.stream = stream;
                m.startFrame = 0;
                m.inFrame = trimIn * kMixFramesPerMs;
                m.lengthFrames = (trimOut - trimIn) * kMixFramesPerMs;
                clips.push_back(std::move(m));
            };
            if (a.audioStream == -2) {
                for (int s = 0; s < nStreams; ++s)
                    addStream(s);
            } else {
                addStream(a.audioStream);
            }
            mixer.setClips(std::move(clips));
            withAudio = true;
            fc.audio_sample_rate = kAudioRate;
            fc.audio_channels = kAudioChannels;
            fc.audio_bitrate_kbps = a.audioBitrateKbps;
            const std::string streamLabel =
                a.audioStream == -2   ? "all " + std::to_string(nStreams) + " streams"
                : a.audioStream == -1 ? "default stream"
                                      : "stream " + std::to_string(a.audioStream);
            std::printf("audio:  AAC stereo %d Hz @ %d kbps (%s, %zu part%s)\n", kAudioRate,
                        a.audioBitrateKbps, streamLabel.c_str(), parts.size(),
                        parts.size() == 1 ? "" : "s");
        }
    }

    exportpipe::FlattenWriter writer;
    if (!writer.open(fc, err))
        die(err);
    if (a.tenBit && !writer.tenBit())
        std::printf("10-bit: not available, encoding 8-bit (%s)\n",
                    writer.tenBitFallback().c_str());
    if (writer.constantQp() >= 0)
        std::printf("rate control: constant QP %d (the encoder's driver offers no bitrate "
                    "control; --bitrate sets the QP)\n",
                    writer.constantQp());
    src->SetFlatTenBit(writer.tenBit());

    // --inset: output frame k is at k / fps on the output timeline.
    std::shared_ptr<exportpipe::InsetCompositor> insets;
    if (!a.insetPath.empty()) {
        exportpipe::FlatVideoReader::Info info;
        if (!exportpipe::FlatVideoReader::probe(a.insetPath, info, err))
            die(err);
        exportpipe::InsetClipJob j;
        j.path = a.insetPath;
        j.startMs = a.insetStartMs;
        j.trimOutMs = info.durationMs;
        j.aspect = double(info.width) / info.height;
        j.frame = a.insetFrame;
        j.lookAt = [look = a.insetLook](int64_t) { return look; };
        insets = std::make_shared<exportpipe::InsetCompositor>(
            std::vector<exportpipe::InsetClipJob>{j}, a.outW, a.outH, fps);
        writer.setFrameHook([insets, fps](int64_t k, uint8_t *y, int ys, uint8_t *uv, int uvs,
                                          bool p010, std::string &e) {
            return insets->composite(exportpipe::TimelineTime::ofFrame(k, fps), y, ys, uv, uvs, e,
                                     p010);
        });
        std::printf("inset:  %s (%dx%d, %lld ms) from %lld ms\n", a.insetPath.c_str(), info.width,
                    info.height, static_cast<long long>(info.durationMs),
                    static_cast<long long>(a.insetStartMs));
    }

    // GPU reproject: when the all-GPU stitch path is active, reproject the
    // equirect to NV12 (P010 for a 10-bit export) on the GPU and hand it
    // straight to the encoder -- no CPU equirect->rectilinear pass, no
    // RGBA->YUV swscale. Needs outW % 4 == 0 and outH % 2 == 0 (the shader's
    // packing).
    const bool gpuDirect = (a.equirect ? src->GpuViewAvailable() : src->GpuReframeAvailable()) &&
                           (a.outW % 4) == 0 && (a.outH % 2) == 0;
    const char *encName = exportpipe::hwEncoderName(a.h265);
    std::printf("reproject: %s, encoder: %s, %s\n",
                gpuDirect ? "GPU (straight to the encoder)" : "CPU (multithreaded scanlines)",
                encName ? encName : "none", writer.tenBit() ? "10-bit (Main 10)" : "8-bit");
    bool depthReported = !writer.tenBit();

    const double halfFrameMs = 500.0 / fps;
    int lastPct = -1;
    int64_t written = 0;
    std::vector<float> pcm;
    // Pane n's pose of output frame `written`.
    const auto panePose = [&](size_t n) {
        const std::vector<view::Pose> &pp = panePoses[n];
        return pp[std::min<size_t>(static_cast<size_t>(written), pp.size() - 1)];
    };
    if (!a.equirect && !rects.empty()) {
        std::vector<stitch::NativeStitchSource::ViewPane> panes;
        for (const pane::Rect &r : rects)
            panes.push_back({r.x, r.y, r.w, r.h});
        src->SetViewPanes(
            panes, [&](int64_t, int n, view::Pose &pose) { pose = panePose(n); }, fillRgba);
    }
    if (a.equirect) {
        grade.effects = fx::Render{};
        grade.setLook(grade.look, grade.lookMix);
    }
    auto stabAt = [&stab](const orbiscore::FramePts &pts, float mOut[9]) {
        if (stab) {
            float m[3][3];
            stab->correctionMatrix(pts.sec(), m);
            std::copy(&m[0][0], &m[0][0] + 9, mOut);
        }
    };
    while (written < frameCount) {
        if (!a.equirect)
            grade.effects.setFrame(uint32_t(written)); // the film grain's frame
        const view::Pose *pose =
            poseCount > 0 ? &poses[static_cast<size_t>(std::min<int64_t>(written, poseCount - 1))]
                          : nullptr;

        if (gpuDirect) {
            stitch::FlatFrame ff = a.equirect
                                       ? src->ReadEquirectFrame(a.outW, a.outH, stabAt, colorGrade)
                                       : src->ReadFlatFrame(
                                             a.outW, a.outH,
                                             [pose, &stabAt](const orbiscore::FramePts &pts,
                                                             view::Pose &p, float s[9]) {
                                                 if (pose)
                                                     p = *pose;
                                                 stabAt(pts, s);
                                             },
                                             colorGrade);
            if (ff.data.empty()) {
                if (!src->GetLastError().empty())
                    die(src->GetLastError());
                break; // clean end-of-clip
            }
            if (ff.timestamp_ms + halfFrameMs < trimIn)
                continue; // straggler ahead of the in-point
            if (!depthReported && !ff.p010)
                std::printf("frames: 8-bit (no fused GPU pass), widened into the 10-bit file\n");
            depthReported = true;
            if (!(ff.p010 ? writer.addP010Frame(ff.data.data(), ff.width, ff.height, err)
                          : writer.addNv12Frame(ff.data.data(), ff.width, ff.height, err)))
                die(err);
        } else {
            stitch::Frame eq = src->ReadFrame();
            if (eq.rgba.empty()) {
                if (!src->GetLastError().empty())
                    die(src->GetLastError());
                break; // clean end-of-clip
            }
            if (eq.timestamp_ms + halfFrameMs < trimIn)
                continue; // straggler ahead of the in-point
            if (!depthReported)
                std::printf("frames: 8-bit (CPU path), widened into the 10-bit file\n");
            depthReported = true;
            float s[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
            if (stab)
                stabAt({eq.timestamp_ms, eq.timestamp_us}, s);
            if (a.equirect) {
                if (!writer.addSphericalEquirectFrame(eq.rgba.data(), eq.width, eq.height,
                                                      stab ? s : nullptr, colorGrade, err))
                    die(err);
            } else {
                std::vector<exportpipe::PaneView> views;
                for (size_t n = 0; n < rects.size(); ++n) {
                    exportpipe::PaneView v;
                    v.x = rects[n].x;
                    v.y = rects[n].y;
                    v.w = rects[n].w;
                    v.h = rects[n].h;
                    if (n > 0)
                        v.pose = panePose(n);
                    else if (pose)
                        v.pose = *pose;
                    views.push_back(v);
                }
                if (!(views.empty()
                          ? writer.addEquirectFrame(eq.rgba.data(), eq.width, eq.height, pose,
                                                    stab ? s : nullptr, colorGrade, err)
                          : writer.addEquirectPanes(eq.rgba.data(), eq.width, eq.height, views,
                                                    fillRgba, stab ? s : nullptr, colorGrade, err)))
                    die(err);
            }
        }
        ++written;
        if (withAudio) {
            const int64_t target = std::llround(written * kAudioRate / fps);
            const int64_t need = target - writer.audioFramesWritten();
            if (need > 0) {
                pcm.assign(static_cast<size_t>(need) * kAudioChannels, 0.0f);
                mixer.mixInto(pcm.data(), writer.audioFramesWritten(), need);
                orbiscore::AudioMixer::limit(pcm.data(), need * kAudioChannels);
                if (!writer.addAudio(pcm.data(), need, err))
                    die(err);
            }
        }
        const int pct = frameCount > 0 ? static_cast<int>(written * 100 / frameCount) : 100;
        if (pct != lastPct) {
            lastPct = pct;
            std::printf("\r  render %3d%%", pct);
            std::fflush(stdout);
        }
    }
    std::printf("\n");

    const int64_t total = writer.finish(err);
    if (total < 0)
        die(err);

    std::printf("done: %lld frames -> %s\n", static_cast<long long>(total), a.output.c_str());
    return 0;
}
