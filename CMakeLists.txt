cmake_minimum_required(VERSION 3.24)
# NCNN_ROOT (below) is a search prefix for ncnn, as this policy makes it.
if(POLICY CMP0144)
    cmake_policy(SET CMP0144 NEW)
endif()
project(orbis-reframe VERSION 0.13.1 LANGUAGES CXX)
if(WIN32)
    # The manifest every program carries (packaging/windows/manifest.rc).
    enable_language(RC)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Warnings for our code, lib/orbis-core/ included; the libraries' headers come
# in as system headers and stay quiet. missing-field-initializers is off: a
# Vulkan struct is filled as {VK_STRUCTURE_TYPE_...} with the rest zero, and
# our own structs with defaults are filled with their first fields only.
# CI builds one target with -DCMAKE_COMPILE_WARNING_AS_ERROR=ON, so a new
# warning fails there; a local build only shows it.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wno-missing-field-initializers)
endif()

# The Windows build (cross-compiled, cmake/mingw-w64-ucrt64.cmake): windows.h
# without its min / max macros, which break std::min and std::max. GCC checks
# MinGW's printf formats against the old msvcrt's, which lacks %zu; the UCRT
# the build links has it, and the Linux build checks the same formats.
if(WIN32)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
    add_compile_options(-Wno-format)
endif()

# moc / rcc run only on the targets that need them (AUTOMOC / AUTORCC set per
# target below) -- the Qt-free libraries and tools get no _autogen step.

find_package(Qt6 REQUIRED COMPONENTS Core Widgets Gui)
# The bundled Lucide .svg icons are drawn through QImageReader by Qt's runtime
# SVG image-format plugin (Debian package qt6-svg-plugins -> libqsvg.so),
# loaded on demand -- no link-time Qt6::Svg dependency, so no qt6-svg-dev
# requirement. theme_test needs the plugin to draw them.
find_package(Vulkan REQUIRED)
find_package(Threads REQUIRED)
find_package(nlohmann_json REQUIRED) # project file (JSON) serialisation, src/core/Project
find_package(ZLIB REQUIRED) # unpacking zips (camera makers' LUT downloads), src/core/ZipReader
find_program(GLSLANG_VALIDATOR NAMES glslangValidator REQUIRED)

enable_testing()

set(SHADER_SOURCES
    src/render/shaders/equirect.vert
    src/render/shaders/equirect.frag
    src/render/shaders/fisheye_view.frag
    src/render/shaders/fisheye_stitch.comp
    src/render/shaders/fisheye_stitch_nv12.comp
    src/render/shaders/reframe_reproject.comp
    src/render/shaders/fisheye_view_nv12.comp
    src/render/shaders/fisheye_equirect_nv12.comp
    src/render/shaders/seam_flow.comp
    src/render/shaders/sharpen.comp
    src/render/shaders/inset.frag
    src/render/shaders/marker.frag
    src/render/shaders/region.frag
)
set(SHADER_BINARY_DIR ${CMAKE_CURRENT_BINARY_DIR}/shaders)
file(MAKE_DIRECTORY ${SHADER_BINARY_DIR})

# Each shader is compiled to SPIR-V as a C array header (glslangValidator --vn)
# and built into the binary through render_shaders (src/render/EmbeddedShaders),
# so nothing is read from disk at run time and the binary can live anywhere
# equirect.vert -> kSpv_equirect_vert. glslang's depfile names the .glsl files
# each one includes (GL_GOOGLE_include_directive), so a change to one -- or a
# newly added one -- recompiles just the shaders that use it.
set(SHADER_HEADERS "")
foreach(SHADER ${SHADER_SOURCES})
    get_filename_component(SHADER_NAME ${SHADER} NAME)
    string(REPLACE "." "_" SHADER_IDENT "kSpv_${SHADER_NAME}")
    set(SPIRV_HEADER ${SHADER_BINARY_DIR}/${SHADER_NAME}.h)
    add_custom_command(
        OUTPUT ${SPIRV_HEADER}
        COMMAND ${GLSLANG_VALIDATOR} -V --quiet
            -I${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders
            --vn ${SHADER_IDENT}
            ${CMAKE_CURRENT_SOURCE_DIR}/${SHADER} -o ${SPIRV_HEADER}
            --depfile ${SPIRV_HEADER}.d
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/${SHADER}
        DEPFILE ${SPIRV_HEADER}.d
        VERBATIM
    )
    list(APPEND SHADER_HEADERS ${SPIRV_HEADER})
endforeach()
# A shader once more with defines: glslang -D<each of DEFINES>, into
# <name>.<suffix>.h as kSpv_<name>_<suffix>. A build carries only the code its
# defines bring in -- compiled in behind a branch, Natural's expressions
# changed how the driver compiles the rest, and with it the last bit of
# existing pictures.
function(orbis_shader_variant SHADER SUFFIX)
    get_filename_component(SHADER_NAME ${SHADER} NAME)
    string(REPLACE "." "_" SHADER_IDENT "kSpv_${SHADER_NAME}_${SUFFIX}")
    set(SPIRV_HEADER ${SHADER_BINARY_DIR}/${SHADER_NAME}.${SUFFIX}.h)
    set(DEFINE_FLAGS "")
    foreach(D ${ARGN})
        list(APPEND DEFINE_FLAGS -D${D})
    endforeach()
    add_custom_command(
        OUTPUT ${SPIRV_HEADER}
        COMMAND ${GLSLANG_VALIDATOR} -V --quiet ${DEFINE_FLAGS}
            -I${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders
            --vn ${SHADER_IDENT}
            ${CMAKE_CURRENT_SOURCE_DIR}/${SHADER} -o ${SPIRV_HEADER}
            --depfile ${SPIRV_HEADER}.d
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/${SHADER}
        DEPFILE ${SPIRV_HEADER}.d
        VERBATIM
    )
    set(SHADER_HEADERS ${SHADER_HEADERS} ${SPIRV_HEADER} PARENT_SCOPE)
endfunction()
# The view shaders' view-shape build (VIEW_SHAPE, view_projection.glsl): what
# a view with Natural or Fisheye above 0 is drawn with. Their effects build
# (EFFECTS, clip_effects.glsl): what a clip with video effects is drawn with,
# with and without the view shape. equirect.frag -> kSpv_equirect_frag_shape,
# kSpv_equirect_frag_fx, kSpv_equirect_frag_shape_fx.
foreach(SHADER src/render/shaders/equirect.frag src/render/shaders/fisheye_view.frag
               src/render/shaders/reframe_reproject.comp src/render/shaders/fisheye_view_nv12.comp)
    orbis_shader_variant(${SHADER} shape VIEW_SHAPE)
    orbis_shader_variant(${SHADER} fx EFFECTS)
    orbis_shader_variant(${SHADER} shape_fx VIEW_SHAPE EFFECTS)
endforeach()
# A flat clip's picture (and an inset's) with its clip's effects.
orbis_shader_variant(src/render/shaders/inset.frag fx EFFECTS)
# Fused equirectangular export with a clip's creative colour look LUT.
orbis_shader_variant(src/render/shaders/fisheye_equirect_nv12.comp fx EFFECTS)
add_custom_target(shaders DEPENDS ${SHADER_HEADERS})

# --- render_shaders: the SPIR-V above, compiled in. No Qt, no Vulkan link --
# just arrays -- so the Qt-free render_gpu_stitch can use it too.
add_library(render_shaders STATIC
    src/render/EmbeddedShaders.h
    src/render/EmbeddedShaders.cpp
    ${SHADER_HEADERS}
)
target_include_directories(render_shaders PUBLIC src/render PRIVATE ${SHADER_BINARY_DIR})

# --- FFmpeg: demux/decode/encode for the stitch layer, export and tools ---
find_package(PkgConfig)
if(PkgConfig_FOUND)
    # libavfilter: atempo time-stretch for clips at speed != 1 (ClipAudioReader).
    # FFmpeg 7.1 at least: libavutil 59.34.100 gave AVVulkanDeviceContext its
    # queue-family array (nb_qf / qf[]), which the Vulkan decoder reads.
    pkg_check_modules(FFMPEG IMPORTED_TARGET
        libavcodec libavformat libavutil>=59.34.100 libswscale libswresample libavfilter)
endif()
if(NOT FFMPEG_FOUND)
    message(STATUS "FFmpeg 7.1 or newer dev packages not found (sudo apt install libavcodec-dev"
        " libavformat-dev libavutil-dev libswscale-dev libswresample-dev libavfilter-dev)")
endif()

# --- OpenCV: optional. Drives the CPU stitch's seam flow, the gyro sync
# fine-tune, residual 2-D stabilization and the plate scan's tracking. Same
# "build it only if present" pattern as the FFmpeg check above. Deliberately
# only core/imgproc/video -- NOT cv::VideoCapture: opencv_videoio drags in
# GStreamer + gdk-pixbuf + a second libGL. (Frames come from
# stitch::NativeStitchSource or system FFmpeg instead.) ---
find_package(OpenCV QUIET COMPONENTS core imgproc video)
if(NOT OpenCV_FOUND)
    message(STATUS "OpenCV not found (sudo apt install libopencv-dev)"
        " -- no CPU seam flow, gyro sync fine-tune, lens calibration, plate scan"
        " or subject tracking")
endif()
# OpenCV 5 moved what we use out of two modules: goodFeaturesToTrack from
# imgproc into `features`, findHomography / estimateAffinePartial2D from
# calib3d into `geometry`. ORBIS_OPENCV_HAS_FEATURES: feature-point tracking
# is there (the sync fine-tune, residual_stab, the plate scan); the seam flow
# and stitch_bench's measures need only the three modules above. The sources
# take the matching headers from <orbis-core/opencv/Features.h> and
# Geometry.h, which test the same version: change both together.
set(ORBIS_OPENCV_HAS_FEATURES ${OpenCV_FOUND})
if(OpenCV_FOUND AND OpenCV_VERSION VERSION_GREATER_EQUAL 5)
    if(NOT TARGET opencv_features)
        message(STATUS "OpenCV ${OpenCV_VERSION} without its features module"
            " -- no gyro sync fine-tune, plate scan or tools/residual_stab")
        set(ORBIS_OPENCV_HAS_FEATURES FALSE)
    endif()
    set(ORBIS_OPENCV_FEATURES opencv_features)
    set(ORBIS_OPENCV_GEOMETRY opencv_geometry)
else()
    set(ORBIS_OPENCV_FEATURES "")
    set(ORBIS_OPENCV_GEOMETRY opencv_calib3d)
endif()

# --- tools/make_hlg_lut: writes the shipped HLG -> Rec.709 LUT
# (resources/luts/) from the BT.2100 formulas; the test checks the shipped
# file is what it writes.
add_executable(make_hlg_lut tools/make_hlg_lut/main.cpp)
add_test(NAME hlg_lut_test
    COMMAND make_hlg_lut --check "${CMAKE_CURRENT_SOURCE_DIR}/resources/luts/HLG to Rec.709.cube")

# --- orbis_version: the version string (src/core/Version) -- PROJECT_VERSION
# (set by `cz bump`, .cz.toml) plus `git describe` metadata, regenerated on
# every build by cmake/GitVersion.cmake.
set(ORBIS_VERSION_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/OrbisVersion.h)
add_custom_target(orbis_version_header
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
        -DVERSION=${PROJECT_VERSION} -DOUT=${ORBIS_VERSION_HEADER}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/GitVersion.cmake
    BYPRODUCTS ${ORBIS_VERSION_HEADER}
    VERBATIM)
add_library(orbis_version STATIC src/core/Version.h src/core/Version.cpp)
add_dependencies(orbis_version orbis_version_header)
target_include_directories(orbis_version PUBLIC src/core
    PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)

# --- orbis_paths: where the data files (models, LUTs) are at run time -- next to
# the executable (<exe>/../share/orbis-reframe), else, in a development build,
# the source tree (src/core/DataPaths). Packaged builds turn
# the fallback off so no build-machine path is left in the binary.
option(ORBIS_SOURCE_TREE_FALLBACK
    "Look for models and LUTs in the source tree when they aren't installed (dev builds)" ON)
add_library(orbis_paths STATIC src/core/DataPaths.h src/core/DataPaths.cpp)
target_include_directories(orbis_paths PUBLIC src/core)
if(ORBIS_SOURCE_TREE_FALLBACK)
    target_compile_definitions(orbis_paths
        PRIVATE ORBIS_SOURCE_MODELS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/resources/models"
                ORBIS_SOURCE_LUTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/resources/luts")
endif()

# --- clip_effects: a clip's video effects and what the renderers apply,
# shared by the model and every render path. Header-only, dependency-free;
# its GLSL twin is src/render/shaders/clip_effects.glsl.
add_library(clip_effects INTERFACE src/core/ClipEffects.h src/core/LookPresets.h
    src/core/Sharpen.h)
target_include_directories(clip_effects INTERFACE src/core)

# --- color_lut: .cube 3D LUTs and color::Grade, what every layer that grades
# shares (the model, the GPU stitch, the CPU export). Dependency-free.
add_library(color_lut STATIC src/core/ColorLut.h src/core/ColorLut.cpp
    src/core/LookPresets.cpp)
target_include_directories(color_lut PUBLIC src/core)
target_link_libraries(color_lut PUBLIC clip_effects)

# --- zip_reader: files out of a .zip (LUT downloads come zipped). zlib only.
add_library(zip_reader STATIC src/core/ZipReader.h src/core/ZipReader.cpp)
target_include_directories(zip_reader PUBLIC src/core)
target_link_libraries(zip_reader PRIVATE ZLIB::ZLIB)

# --- audio_output: the sound card, through miniaudio (external/miniaudio,
# one header, compiled into this library alone). miniaudio loads libpulse /
# ALSA / JACK at run time, so nothing is linked and no dev package needed.
# Qt-free, so its test needs no Qt either.
add_library(audio_output STATIC src/ui/AudioOutput.h src/ui/AudioOutput.cpp)
target_include_directories(audio_output PUBLIC src/ui)
target_include_directories(audio_output SYSTEM PRIVATE external/miniaudio)
target_link_libraries(audio_output PRIVATE Threads::Threads ${CMAKE_DL_LIBS} m)

# --- view_projection: the flat view's pose and projection, shared by every
# implementation of the view (viewport, GPU and CPU export, tracker).
# Header-only, dependency-free; its GLSL twin is
# src/render/shaders/view_projection.glsl.
add_library(view_projection INTERFACE src/core/ViewProjection.h)
target_include_directories(view_projection INTERFACE src/core)

# --- reframe_model: the src/core edit model (ClipItem, Timeline, Project, ...).
# Qt Core + JSON only -- no FFmpeg / Vulkan -- so the model tests build
# without the FFmpeg block below. src/stitch and src/privacy are on the path
# for the header-only POD settings Project.h / ClipItem.h store
# (stitch::PreviewStitchConfig, privacy::BlurAddition / BlurRemoval).
add_library(reframe_model STATIC
    src/core/AudioLimits.h
    src/core/Autosave.cpp
    src/core/Autosave.h
    src/core/ClipEffects.h
    src/core/ClipItem.cpp
    src/core/ClipItem.h
    src/core/SourceGap.h
    src/core/SourceStitch.h
    src/core/TrackClip.cpp
    src/core/TrackClip.h
    src/core/Gauge.h
    src/core/HighlightMarks.cpp
    src/core/HighlightMarks.h
    src/core/InsetGeometry.h
    src/core/KeyTrack.h
    src/core/LensCalibrationJson.cpp
    src/core/LensCalibrationJson.h
    src/core/LensCalibrationStore.cpp
    src/core/LensCalibrationStore.h
    src/core/Log.h
    src/core/MediaPool.cpp
    src/core/MediaPool.h
    src/core/OpenRange.cpp
    src/core/OpenRange.h
    src/core/ProjectLock.cpp
    src/core/ProjectLock.h
    src/core/Timeline.cpp
    src/core/Timeline.h
    src/core/Project.cpp
    src/core/Project.h
    src/core/ProjectFolder.cpp
    src/core/ProjectFolder.h
    src/core/ProjectLibrary.cpp
    src/core/ProjectLibrary.h
    src/core/OutputSettings.h
    src/core/PaneLayout.h
    src/core/ReframeTrack.cpp
    src/core/ReframeTrack.h
    src/core/MotionTelemetry.cpp
    src/core/MotionTelemetry.h
    src/core/SourceTimeMap.cpp
    src/core/SourceTimeMap.h
    src/core/Telemetry.cpp
    src/core/Telemetry.h
    src/core/Title.h
    src/core/TitleClock.cpp
    src/core/TitleClock.h
    src/core/Transition.h
)
set_target_properties(reframe_model PROPERTIES AUTOMOC ON)
target_include_directories(reframe_model PUBLIC src/core src/stitch src/privacy)
target_link_libraries(reframe_model PUBLIC Qt6::Core nlohmann_json::nlohmann_json
    orbis-core::orbiscore color_lut
    view_projection clip_effects PRIVATE zip_reader)

# --- privacy_data: the privacy blur's plate-scan result + its cache file
# (src/privacy/PlateScanData). Dependency-free, so the app can always apply a
# scan it has; making one needs privacy_scan (OpenCV + ncnn, below).
add_library(privacy_data STATIC
    src/privacy/PlateScanData.h
    src/privacy/PlateScanData.cpp
    src/privacy/BlurAddition.h
    src/privacy/BlurRemoval.h
)
target_include_directories(privacy_data PUBLIC src/privacy)
target_link_libraries(privacy_data PUBLIC orbis-core::orbiscore)

# --- gpu_choice: the one GPU the app runs on (src/core/GpuChoice) -- the
# viewport, the decode / stitch device, the standalone stitcher, the VA-API
# encoder and the plate scan all take it. Needs only Vulkan, so the headless
# stitcher can link it.
add_library(gpu_choice STATIC src/core/GpuChoice.h src/core/GpuChoice.cpp src/core/Log.h)
target_include_directories(gpu_choice PUBLIC src/core)
target_link_libraries(gpu_choice PUBLIC Vulkan::Vulkan)

# --- render_gpu_stitch: headless Vulkan compute port of the lib/orbis-core/ CPU
# fisheye->equirect stitch. Its own
# VkInstance/VkDevice so it works from a CLI tool or inside the Qt app. Links
# Vulkan + orbiscore (for orbiscore::StitchGpuParams, the shared geometry struct) only --
# no Qt, no FFmpeg. Consumed by NativeStitchSource via stitch.
add_library(render_gpu_stitch STATIC
    src/render/LensFrame.h
    src/render/VulkanFisheyeStitcher.h
    src/render/VulkanFisheyeStitcher.cpp
    src/render/VulkanFisheyeStitcherImpl.h
    src/render/VulkanFisheyeStitcherSetup.cpp
    src/render/VulkanSeamFlow.cpp
    src/render/VulkanLut.h
    src/render/VulkanLut.cpp
    src/render/VulkanEffects.h
    src/render/VulkanEffects.cpp
    src/render/VulkanSharpen.h
    src/render/VulkanSharpen.cpp
)
target_include_directories(render_gpu_stitch PUBLIC src/render)
target_link_libraries(render_gpu_stitch PUBLIC orbis-core::orbiscore color_lut view_projection
    Vulkan::Vulkan PRIVATE render_shaders gpu_choice)

if(FFMPEG_FOUND)
    # --- vulkan_hw_device: the process's one FFmpeg Vulkan device, shared by
    # the lens decoders (and the stitch that adopts it) and a *_vulkan export
    # encoder (src/core/VulkanHwDevice).
    add_library(vulkan_hw_device STATIC src/core/VulkanHwDevice.h src/core/VulkanHwDevice.cpp)
    target_include_directories(vulkan_hw_device PUBLIC src/core)
    target_link_libraries(vulkan_hw_device PUBLIC Vulkan::Vulkan PRIVATE PkgConfig::FFMPEG gpu_choice)

    # --- vaapi_decode: the process's VA-API device for the lens decoders and
    # what its driver decodes (src/core/VaapiDecode). libva for the latter:
    # FFmpeg doesn't list a device's decode profiles. FFmpeg's own VA-API
    # support loads libva anyway; this only adds the headers to the build.
    # VA-API is Linux's: on Windows there is no device, and it says so.
    add_library(vaapi_decode STATIC src/core/VaapiDecode.h src/core/VaapiDecode.cpp)
    target_include_directories(vaapi_decode PUBLIC src/core)
    target_link_libraries(vaapi_decode PRIVATE PkgConfig::FFMPEG gpu_choice)
    if(NOT WIN32)
        pkg_check_modules(LIBVA REQUIRED IMPORTED_TARGET libva)
        target_link_libraries(vaapi_decode PRIVATE PkgConfig::LIBVA)
    endif()
endif()

# --- lib/orbis-core: the camera-file and sphere library (file metadata and
# telemetry, lens models, seam work, stabilizer, decode, audio), with its
# own CMakeLists.txt, tests and tools. Its binaries land next to the app's,
# so build/orbis_stitch etc. stay where they were.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_subdirectory(lib/orbis-core)

# --- stitch_bench_metrics: tools/stitch_bench's measurements on stitched
# pictures (no GPU, no clip), so stitch_bench_test can check them.
if(OpenCV_FOUND)
    add_library(stitch_bench_metrics STATIC
        tools/stitch_bench/Metrics.h
        tools/stitch_bench/Metrics.cpp
    )
    target_include_directories(stitch_bench_metrics PUBLIC tools/stitch_bench ${OpenCV_INCLUDE_DIRS})
    target_link_libraries(stitch_bench_metrics PUBLIC opencv_core opencv_imgproc opencv_video)

    add_executable(stitch_bench_test tests/stitch_bench_test.cpp)
    target_link_libraries(stitch_bench_test PRIVATE stitch_bench_metrics)
    add_test(NAME stitch_bench_test COMMAND stitch_bench_test)
endif()

if(FFMPEG_FOUND)
    # --- tools/audio_filter_bench: test bench for the audio noise filters --
    # decodes one audio stream (AudioDemux) to WAV, runs the app's filters
    # on it and scores the result; run_all.sh adds DeepFilterNet / afftdn.
    add_executable(audio_filter_bench tools/audio_filter_bench/main.cpp)
    target_link_libraries(audio_filter_bench PRIVATE orbis-core::media orbis_paths
        PkgConfig::FFMPEG)
endif()

# --- src/stitch: the Stitch Integration Layer. IStitchSource is served entirely by
# stitch::NativeStitchSource: trailer/calibration parse -> lib/orbis-core/
# Vulkan video decode + Vulkan compute fisheye->equirect stitch, in-process,
# frame-at-time-T.
if(FFMPEG_FOUND)
    # --- camera: the common clip description (src/camera/ClipMetadata.h) and
    # a reader per camera family filling it; the rest of the app reads clips
    # only through it. Also the Media information panel's probe. Links no Qt.
    add_library(camera STATIC
        src/camera/ClipMetadata.h
        src/camera/ClipMetadata.cpp
        src/camera/CameraReader.h
        src/camera/Insta360Reader.h
        src/camera/Insta360Reader.cpp
        src/camera/DjiReader.h
        src/camera/DjiReader.cpp
        src/camera/GoproReader.h
        src/camera/GoproReader.cpp
        src/camera/ReaderUtil.h
        src/camera/ReaderUtil.cpp
        src/camera/MediaInfo.h
        src/camera/MediaInfo.cpp
        # The clip report: a file's structure, metadata and what the app made
        # of it, for an owner to attach to an issue.
        src/camera/ClipReport.h
        src/camera/ClipReport.cpp
        src/camera/ReportUtil.h
        src/camera/ReportUtil.cpp
    )
    target_include_directories(camera PUBLIC src/camera)
    target_link_libraries(camera PUBLIC orbis-core::orbiscore orbis-core::media
        nlohmann_json::nlohmann_json PRIVATE PkgConfig::FFMPEG)

    # --- stitch: IStitchSource + NativeStitchSource + the clip probe. Pulls
    # in the lib/orbis-core/ cleanroom stitch core (orbiscore + orbiscore_media,
    # the latter carrying the Vulkan-video decoder) and render_gpu_stitch (the
    # Vulkan compute stitch). Links no Qt.
    add_library(stitch STATIC
        src/stitch/IStitchSource.h
        src/stitch/LensCalibration.h
        src/stitch/NativeStitchSource.h
        src/stitch/NativeStitchSource.cpp
        src/stitch/ProbeClip.h
        src/stitch/ProbeClip.cpp
        src/stitch/ClipMeasure.h
        src/stitch/ClipMeasure.cpp
        src/stitch/ClipSeam.h
        src/stitch/ClipSeam.cpp
        src/stitch/ClipLensColour.h
        src/stitch/ClipLensColour.cpp
        src/stitch/ClipSeamAnalysis.h
        src/stitch/ClipSeamAnalysis.cpp
    )
    target_include_directories(stitch PUBLIC src/stitch)
    target_link_libraries(stitch PUBLIC camera orbis-core::orbiscore orbis-core::media
        render_gpu_stitch
        PRIVATE vulkan_hw_device vaapi_decode PkgConfig::FFMPEG)
    # The CPU stitch estimates the seam flow with OpenCV
    # (orbiscore::SeamFlowEstimator); without it only the GPU stitch has one.
    if(TARGET orbis-core::seam_flow)
        target_link_libraries(stitch PUBLIC orbis-core::seam_flow)
        target_compile_definitions(stitch PRIVATE ORBIS_SEAM_FLOW=1)
    endif()

    # --- src/export/reframe_flatten: the reproject + encode half of the flat
    # export -- take equirect frames (from stitch::NativeStitchSource in memory, or
    # an .mp4 intermediate), CPU-reproject each against the caller-baked pose
    # array, NVENC-encode + mux. Links system FFmpeg only.
    add_library(reframe_flatten STATIC
        src/export/ReframeFlatten.h
        src/export/ReframeFlatten.cpp
        src/export/ReframeRenderer.h
        src/export/ReframeRenderer.cpp
        src/export/SpatialMetadata.h
        src/export/SpatialMetadata.cpp
        # Flat video insets -- decode, and composite into the output.
        src/export/FlatVideoReader.h
        src/export/FlatVideoReader.cpp
        src/export/InsetCompositor.h
        src/export/InsetCompositor.cpp
        src/export/PictureSource.h
        src/export/StillSource.h
    )
    # src/core for the Qt-free InsetGeometry.h (the shared inset placement).
    target_include_directories(reframe_flatten PUBLIC src/export src/core)
    target_link_libraries(reframe_flatten PUBLIC PkgConfig::FFMPEG Threads::Threads color_lut
        view_projection
        PRIVATE vulkan_hw_device gpu_choice orbis-core::orbiscore)

    # --- orbis_app: the whole app but main() -- the executable below, and
    # tests/main_window_test, which builds a MainWindow without a GPU.
    add_library(orbis_app STATIC
        src/ui/MainWindow.cpp
        src/ui/MainWindowColour.cpp
        src/ui/MainWindowPrivacy.cpp
        src/ui/MainWindowStitchStab.cpp
        src/ui/MainWindowSubject.cpp
        src/ui/MainWindowLibrary.cpp
        src/ui/MainWindowExport.cpp
        src/ui/MainWindowTransitions.cpp
        src/ui/MainWindowEffects.cpp
        src/ui/MainWindowSource.cpp
        src/ui/MainWindow.h
        src/ui/AudioPlayer.cpp
        src/ui/AudioPlayer.h
        src/ui/ClipBackend.cpp
        src/ui/ClipBackend.h
        src/ui/ClipMeasurements.cpp
        src/ui/ClipMeasurements.h
        src/ui/ClipFactsCache.cpp
        src/ui/ClipFactsCache.h
        src/ui/TelemetryCache.cpp
        src/ui/TelemetryCache.h
        src/ui/ShortcutHelp.cpp
        src/ui/ShortcutHelp.h
        src/ui/SmokeTest.cpp
        src/ui/SmokeTest.h
        src/ui/StabilizerCache.cpp
        src/ui/StabilizerCache.h
        src/ui/FrameViewCache.cpp
        src/ui/FrameViewCache.h
        src/ui/PlaybackController.cpp
        src/ui/PlaybackController.h
        src/ui/DecodePace.h
        src/ui/PlaybackControllerDecoder.cpp
        src/ui/BlankClipSource.cpp
        src/ui/PlaybackTuning.h
        src/ui/InsetFeed.cpp
        src/ui/InsetFeed.h
        src/ui/GaugeRender.cpp
        src/ui/GaugeRender.h
        src/ui/OverlayText.cpp
        src/ui/OverlayText.h
        src/ui/PictureCache.h
        src/ui/GaugeSource.cpp
        src/ui/GaugeSource.h
        src/ui/TitlePresets.cpp
        src/ui/TitlePresets.h
        src/ui/TitleRender.cpp
        src/ui/TitleRender.h
        src/ui/TitleSource.cpp
        src/ui/TitleSource.h
        src/ui/TitlesPanel.cpp
        src/ui/TitlesPanel.h
        src/ui/DoubleClickToAddList.h
        src/ui/TransitionsPanel.cpp
        src/ui/TransitionsPanel.h
        src/ui/EffectsPanel.cpp
        src/ui/EffectsPanel.h
        src/ui/LookNames.h
        src/ui/ClipViewSource.cpp
        src/ui/ClipViewSource.h
        src/ui/LayerLease.cpp
        src/ui/LayerLease.h
        src/ui/LentClipView.cpp
        src/ui/LentClipView.h
        src/ui/EditToolbar.cpp
        src/ui/EditToolbar.h
        src/ui/PlayerBar.cpp
        src/ui/ProxyOfferBar.cpp
        src/ui/ProxyOfferBar.h
        src/ui/PlayerBar.h
        src/ui/TimelineWidget.cpp
        src/ui/TimelineWidget.h
        src/ui/TimelineWidgetInput.cpp
        src/ui/TimelineWidgetLayout.h
        src/ui/TimelineWidgetPaint.cpp
        src/ui/TrackFiles.cpp
        src/ui/TrackFiles.h
        src/ui/WaveformCache.cpp
        src/ui/WaveformCache.h
        src/ui/ReframeExportController.cpp
        src/ui/ReframeExportController.h
        src/ui/ExportOptionsDialog.cpp
        src/ui/ExportOptionsDialog.h
        src/ui/ExportRunner.cpp
        src/ui/ExportRunner.h
        src/ui/RenderJobs.cpp
        src/ui/RenderJobs.h
        src/ui/SettingsSidebar.cpp
        src/ui/SettingsSidebar.h
        src/ui/TabSidebar.cpp
        src/ui/TabSidebar.h
        src/ui/MediaImporter.cpp
        src/ui/MediaImporter.h
        src/ui/DurationText.h
        src/ui/MediaPoolPanel.cpp
        src/ui/MediaPoolPanel.h
        src/ui/MediaProbe.cpp
        src/ui/MediaProbe.h
        src/ui/MediaRemoval.cpp
        src/ui/MediaRemoval.h
        src/ui/ThumbnailCache.cpp
        src/ui/ThumbnailCache.h
        src/ui/SettingsPanel.cpp
        src/ui/SettingsPanel.h
        src/ui/panels/StitchingPanel.cpp
        src/ui/panels/StitchingPanel.h
        src/ui/panels/ReframePanel.cpp
        src/ui/panels/ReframePanel.h
        src/ui/panels/SplitScreenPanel.cpp
        src/ui/panels/SplitScreenPanel.h
        src/ui/panels/EaseCombo.h
        src/ui/panels/PanelFields.h
        src/ui/panels/TitleLookPanel.cpp
        src/ui/panels/TitleLookPanel.h
        src/ui/panels/GaugePanel.cpp
        src/ui/panels/GaugePanel.h
        src/ui/panels/AnimationPanel.cpp
        src/ui/panels/AnimationPanel.h
        src/ui/panels/StabilizationPanel.cpp
        src/ui/panels/StabilizationPanel.h
        src/ui/panels/AudioPanel.cpp
        src/ui/panels/AudioPanel.h
        src/ui/panels/ColourPanel.cpp
        src/ui/panels/ColourPanel.h
        src/ui/panels/ClipEffectsPanel.cpp
        src/ui/panels/ClipEffectsPanel.h
        src/ui/panels/OverlayPanel.cpp
        src/ui/panels/OverlayPanel.h
        src/ui/panels/TitleTextPanel.cpp
        src/ui/panels/TitleTextPanel.h
        src/ui/panels/TransitionPanel.cpp
        src/ui/panels/TransitionPanel.h
        src/ui/panels/PrivacyPanel.cpp
        src/ui/panels/PrivacyPanel.h
        src/ui/PlateScanCache.cpp
        src/ui/PrivacyBlur.cpp
        src/ui/PrivacyBlur.h
        src/ui/PlateScanCache.h
        src/ui/panels/MediaInfoPanel.cpp
        src/ui/panels/MediaInfoPanel.h
        src/render/EquirectViewportWindow.cpp
        src/render/EquirectViewportRenderer.h
        src/render/EquirectViewportRenderer.cpp
        src/render/EquirectViewportRendererFrame.cpp
        src/render/EquirectViewportRendererSharpen.cpp
        src/render/EquirectViewportWindow.h
        src/render/FrameStats.h
        src/ui/AboutDialog.cpp
        src/ui/ClipReportDialog.h
        src/ui/ClipReportDialog.cpp
        src/ui/ClipReportMeasure.h
        src/ui/ClipReportMeasure.cpp
        src/ui/AboutDialog.h
        src/ui/UserManual.cpp
        src/ui/UserManual.h
        src/ui/ClipThumbnail.cpp
        src/ui/ClipThumbnail.h
        src/ui/NewProjectDialog.cpp
        src/ui/NewProjectDialog.h
        src/ui/OutputSettingsEditor.cpp
        src/ui/OutputSettingsEditor.h
        src/ui/ProjectFiles.cpp
        src/ui/ProjectFiles.h
        src/ui/ProjectSettingsDialog.cpp
        src/ui/ProjectSettingsDialog.h
        src/ui/ProjectLibraryPage.cpp
        src/ui/ProjectLibraryPage.h
        src/ui/SystemCheck.cpp
        src/ui/SystemCheck.h
        src/ui/Theme.cpp
        src/ui/Theme.h
        src/ui/UntestedCameraNotice.cpp
        src/ui/UntestedCameraNotice.h
        src/ui/GpuSetting.cpp
        src/ui/GpuSetting.h
    )
    set_target_properties(orbis_app PROPERTIES AUTOMOC ON)
    target_include_directories(orbis_app PUBLIC src/ui)
    # reframe_flatten pulls system FFmpeg into orbis-reframe for the export's
    # decode/reproject/encode half.
    target_link_libraries(orbis_app PUBLIC
        Qt6::Widgets Qt6::Gui Vulkan::Vulkan reframe_model stitch reframe_flatten
        orbis-core::orbiscore privacy_data render_shaders orbis_paths orbis_version audio_output
        vulkan_hw_device vaapi_decode gpu_choice)

    # The resources go into each executable: a static library's resource
    # initializer would be dropped by the linker.
    add_executable(orbis-reframe src/ui/main.cpp resources/resources.qrc)
    set_target_properties(orbis-reframe PROPERTIES AUTOMOC ON AUTORCC ON)
    target_link_libraries(orbis-reframe PRIVATE orbis_app)
    # A GUI program on Windows: no console window of its own (main.cpp writes
    # to the terminal it was started from), with its icon.
    set_target_properties(orbis-reframe PROPERTIES WIN32_EXECUTABLE ON)
    if(WIN32)
        target_sources(orbis-reframe PRIVATE packaging/windows/orbis-reframe.rc)
    endif()

    # Installed layout -- the same under /usr (.deb)
    # and in the tarball (cmake/Packaging.cmake): bin/orbis-reframe,
    # lib/orbis-reframe/ when ncnn is bundled (INSTALL_RPATH set with that,
    # below), share/orbis-reframe/models/ (core::paths finds it from the
    # binary's own location), share/doc/orbis-reframe/ (licenses, the manual),
    # the desktop entry, icon and file types (the .deb's install runs
    # shared-mime-info's and desktop-file-utils' triggers on them).
    # On Windows the program is at the top of the folder, beside its DLLs
    # (scripts/package.sh --target windows collects them), with no desktop
    # entry, icon theme or MIME files.
    if(WIN32)
        install(TARGETS orbis-reframe RUNTIME DESTINATION .)
    else()
        install(TARGETS orbis-reframe RUNTIME DESTINATION bin)
    endif()
    install(DIRECTORY resources/models/ DESTINATION share/orbis-reframe/models)
    install(DIRECTORY resources/luts/ DESTINATION share/orbis-reframe/luts)
    if(NOT WIN32)
        install(FILES packaging/orbis-reframe.desktop DESTINATION share/applications)
        install(FILES packaging/orbis-reframe-mime.xml DESTINATION share/mime/packages
            RENAME orbis-reframe.xml)
        install(FILES packaging/orbis-reframe.svg DESTINATION share/icons/hicolor/scalable/apps)
    endif()
    install(FILES LICENSE README.md THIRD_PARTY.md resources/icons/LICENSE.lucide
        DESTINATION share/doc/orbis-reframe)
    # Licenses of what is compiled in or bundled (THIRD_PARTY.md); the models'
    # own come with resources/models/. ncnn's is installed with ncnn, below.
    install(FILES packaging/licenses/nlohmann-json-LICENSE.MIT
        DESTINATION share/doc/orbis-reframe/licenses)
    install(FILES external/miniaudio/LICENSE DESTINATION share/doc/orbis-reframe/licenses
        RENAME miniaudio-LICENSE)
    install(FILES lib/orbis-core/LICENSE-MIT DESTINATION share/doc/orbis-reframe/licenses
        RENAME orbis-core-LICENSE-MIT)
    install(FILES lib/orbis-core/LICENSE-APACHE DESTINATION share/doc/orbis-reframe/licenses
        RENAME orbis-core-LICENSE-APACHE)
    install(DIRECTORY docs/manual/ DESTINATION share/doc/orbis-reframe/manual)

    add_executable(stitch_source_smoke tools/stitch_source_smoke/main.cpp)
    target_link_libraries(stitch_source_smoke PRIVATE stitch reframe_model vulkan_hw_device)

    # --- tools/playback_bench: per-mode decode / stitch / copy-back /
    # seek timings on the all-GPU path. Measure-only.
    add_executable(playback_bench tools/playback_bench/main.cpp)
    target_link_libraries(playback_bench PRIVATE stitch vulkan_hw_device PkgConfig::FFMPEG)

    # --- tools/view_compare: the fused fisheye -> view pass against the
    # equirect + reproject path (PSNR / sharpness per pose). Measure-only.
    add_executable(view_compare tools/view_compare/main.cpp)
    target_link_libraries(view_compare PRIVATE stitch)

    # --- tools/seam_regress: the seam on a list of frames -- played in,
    # seeked cold and on the CPU -- measured and compared with a baseline
    # run. Measure-only.
    add_executable(seam_regress tools/seam_regress/main.cpp)
    target_link_libraries(seam_regress PRIVATE stitch)

    # --- tools/reframe_export: parse args, load the --keys file into
    # a real ReframeTrack, bake one pose per output frame, then drive
    # stitch::NativeStitchSource -> exportpipe::FlattenWriter (reproject + NVENC).
    add_executable(reframe_export tools/reframe_export/main.cpp)
    target_include_directories(reframe_export PRIVATE src/stitch src/export src/core)
    target_link_libraries(reframe_export PRIVATE reframe_model stitch reframe_flatten)

    # --- tools/residual_stab: residual 2-D stabilization end to end.
    # stitch::NativeStitchSource (in-process GPU stitch) -> grayscale equirect -> orbiscore::ResidualPanEstimator,
    # with the gyro de-rotation (orbiscore::GyroStabilizer) folded in; optionally
    # renders a de-rotated / de-rotated+residual-2D clip through the GPU reproject
    # path (exportpipe::FlattenWriter).
    if(OpenCV_FOUND)
        # --- privacy_scan: the privacy blur's number-plate scan
        # (src/privacy/PlateScanner): gyro-levelled
        # tiles -> YOLOv9 plate model (resources/models/plates) on ncnn / Vulkan
        # -> tracks + quad tracker -> regions for the stitch to mosaic. An
        # installed ncnn is linked and not shipped; a fetched or NCNN_ROOT
        # copy is bundled in lib/orbis-reframe/. Search order: explicit
        # NCNN_ROOT, then an installed ncnn, then the fetched copy
        # (scripts/fetch_ncnn.sh) — if the machine already has ncnn, that
        # copy is used and the fetch is ignored. Without ncnn the app can't
        # scan (the Privacy panel says so) but still applies a scan it has.
        set(NCNN_FETCHED
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/ncnn/ncnn-20261020-ubuntu-2404-shared)
        if(WIN32)
            # Built from source for Windows (scripts/fetch_ncnn.sh --windows).
            set(NCNN_FETCHED
                ${CMAKE_CURRENT_SOURCE_DIR}/third_party/ncnn/ncnn-20261020-windows-mingw)
        endif()
        if(NCNN_ROOT)
            find_package(ncnn CONFIG PATHS ${NCNN_ROOT}/lib/cmake/ncnn NO_DEFAULT_PATH)
        else()
            find_package(ncnn CONFIG QUIET)
            if(NOT ncnn_FOUND AND EXISTS ${NCNN_FETCHED}/lib/cmake/ncnn)
                find_package(ncnn CONFIG PATHS ${NCNN_FETCHED}/lib/cmake/ncnn NO_DEFAULT_PATH)
            endif()
        endif()
        # Bundle by where the copy is, not by which find_package found it: a
        # reconfigure finds the fetched copy through the cached ncnn_DIR in
        # the first, unrestricted call.
        set(ORBIS_NCNN_BUNDLED FALSE)
        if(ncnn_FOUND)
            foreach(own IN ITEMS "${NCNN_ROOT}" "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ncnn")
                if(own)
                    cmake_path(IS_PREFIX own "${ncnn_DIR}" NORMALIZE inside)
                    if(inside)
                        set(ORBIS_NCNN_BUNDLED TRUE)
                    endif()
                endif()
            endforeach()
        endif()
        if(ncnn_FOUND AND ORBIS_OPENCV_HAS_FEATURES AND TARGET ${ORBIS_OPENCV_GEOMETRY})
            add_library(privacy_scan STATIC
                src/privacy/PlateScanner.h src/privacy/PlateScanner.cpp
                src/privacy/PlateTracking.h src/privacy/PlateTracking.cpp
                src/privacy/StitchFrameSource.h src/privacy/StitchFrameSource.cpp)
            target_include_directories(privacy_scan PUBLIC src/privacy PRIVATE ${OpenCV_INCLUDE_DIRS})
            target_link_libraries(privacy_scan PUBLIC privacy_data stitch
                PRIVATE orbis_paths gpu_choice ncnn opencv_core opencv_imgproc opencv_video
                ${ORBIS_OPENCV_FEATURES} ${ORBIS_OPENCV_GEOMETRY})


            # tools/plate_scan: the scan from the command line, plus stills of
            # the blur through the app's stitch paths (equirect and fused view).
            add_executable(plate_scan tools/plate_scan/main.cpp)
            target_include_directories(plate_scan PRIVATE src/stitch)
            target_link_libraries(plate_scan PRIVATE stitch privacy_scan)

            add_executable(plate_scanner_test tests/plate_scanner_test.cpp)
            target_link_libraries(plate_scanner_test PRIVATE privacy_scan)
            target_compile_definitions(plate_scanner_test PRIVATE PLATE_MODEL_PARAM=\"${CMAKE_CURRENT_SOURCE_DIR}/resources/models/plates/yolo_v9_s_608_license_plates_heads.ncnn.param\")
            add_test(NAME plate_scanner_test COMMAND plate_scanner_test)

            target_sources(orbis_app PRIVATE src/ui/PlateScanJob.cpp src/ui/PlateScanJob.h
                src/ui/PlateJobController.cpp src/ui/PlateJobController.h)
            install(FILES packaging/licenses/ncnn-LICENSE.txt
                DESTINATION share/doc/orbis-reframe/licenses)
            if(ORBIS_NCNN_BUNDLED AND NOT WIN32)
                # Fetched / NCNN_ROOT copy: ship next to the app (INSTALL_RPATH).
                install(IMPORTED_RUNTIME_ARTIFACTS ncnn LIBRARY DESTINATION lib/orbis-reframe)
                set_target_properties(orbis-reframe PROPERTIES
                    INSTALL_RPATH "\$ORIGIN/../lib/orbis-reframe")
                message(STATUS "ncnn: bundling into lib/orbis-reframe/ (fetched or NCNN_ROOT)")
            elseif(WIN32)
                message(STATUS "ncnn: bundled beside the program by scripts/package_windows.sh")
            else()
                message(STATUS "ncnn: using the installed copy (not bundling)")
            endif()
            target_link_libraries(orbis_app PUBLIC privacy_scan)
            target_compile_definitions(orbis_app PUBLIC ORBIS_REFRAME_HAVE_PLATE_SCAN)
        elseif(NOT ncnn_FOUND)
            message(STATUS "ncnn not found (install ncnn, or scripts/fetch_ncnn.sh / NCNN_ROOT)"
                " -- no plate scan")
        else()
            message(STATUS "OpenCV without feature tracking or ${ORBIS_OPENCV_GEOMETRY}"
                " -- no plate scan")
        endif()

        # --- clip_sync: per-clip video<->IMU sync fine-tune --
        # NativeStitchSource windows -> orbiscore::SyncEstimator. OpenCV
        # via orbiscore_optical, so optional: without it the app skips the
        # fine-tune.
        if(TARGET orbis-core::optical)
            add_library(clip_sync STATIC src/stitch/ClipSync.h src/stitch/ClipSync.cpp
                # The IMU's axes measured from the picture (a clip report's).
                src/stitch/ClipAxisMap.h src/stitch/ClipAxisMap.cpp)
            target_include_directories(clip_sync PUBLIC src/stitch)
            target_link_libraries(clip_sync PUBLIC stitch orbis-core::optical)
        endif()

        # --- lens_calibration: a camera's own lens calibration from a clip
        # of the chart (src/calib/): ChArUco corners in both lenses, the
        # stitch's lens model fitted to them. Needs OpenCV's objdetect (in
        # libopencv-dev); without it the app has no "Calibrate lenses".
        if(TARGET opencv_objdetect)
            add_library(lens_calibration STATIC
                src/calib/ChartBoard.h
                src/calib/ChartBoard.cpp
                src/calib/ChartDetector.h
                src/calib/ChartDetect.h
                src/calib/ChartDetect.cpp
                src/calib/LensFit.h
                src/calib/LensFit.cpp
            )
            target_include_directories(lens_calibration PUBLIC src/calib
                PRIVATE ${OpenCV_INCLUDE_DIRS})
            target_link_libraries(lens_calibration PUBLIC camera orbis-core::orbiscore
                orbis-core::media
                PRIVATE opencv_core opencv_imgproc opencv_objdetect)
            target_include_directories(lens_calibration PUBLIC src/stitch)

            # tools/lens_calib: the calibration without the app.
            add_executable(lens_calib tools/lens_calib/main.cpp)
            target_link_libraries(lens_calib PRIVATE lens_calibration reframe_model)

            add_executable(lens_calib_test tests/lens_calib_test.cpp)
            target_link_libraries(lens_calib_test PRIVATE lens_calibration reframe_model)
            add_test(NAME lens_calib_test COMMAND lens_calib_test)

            target_sources(orbis_app PRIVATE src/ui/LensCalibrationDialog.cpp
                src/ui/LensCalibrationDialog.h)
            target_link_libraries(orbis_app PUBLIC lens_calibration)
            target_compile_definitions(orbis_app PUBLIC ORBIS_REFRAME_HAVE_LENS_CALIBRATION)
        else()
            message(STATUS "OpenCV objdetect module not found -- no lens calibration")
        endif()

        # --- tools/stitch_bench: any stitcher's sphere over a stretch of a
        # clip -- the app's or a stitched video such as Insta360 Studio's
        # export -- against a reference video: PSNR, geometry, the band's
        # movement and doubling, the seam strips as a video. Measure-only;
        # the measurements are stitch_bench_metrics (tested by
        # stitch_bench_test).
        add_executable(stitch_bench tools/stitch_bench/main.cpp)
        target_include_directories(stitch_bench PRIVATE src/stitch src/export)
        target_link_libraries(stitch_bench PRIVATE stitch stitch_bench_metrics reframe_flatten
            reframe_model)

        if(TARGET clip_sync)
            add_executable(residual_stab tools/residual_stab/main.cpp)
            target_include_directories(residual_stab PRIVATE src/stitch src/export)
            target_link_libraries(residual_stab PRIVATE stitch orbis-core::optical
                reframe_flatten clip_sync)
        endif()

        # --- subject_track: object tracking (src/track/) -- a gyro-stabilized
        # rectilinear crop around the subject, OpenCV CSRT tracking it and
        # VitTrack (ONNX via opencv_dnn, resources/models/vittrack) scoring it,
        # the path reduced to reframe keys. Needs the contrib tracking + dnn
        # modules (libopencv-contrib-dev); without them the app hides "Track
        # subject" and tools/track_subject isn't built.
        if(TARGET opencv_tracking AND TARGET opencv_dnn AND TARGET opencv_imgcodecs)
            add_library(subject_track STATIC
                src/track/TrackGeometry.h
                src/track/SubjectTracker.h
                src/track/SubjectTracker.cpp
            )
            target_include_directories(subject_track PUBLIC src/track
                PRIVATE src/export ${OpenCV_INCLUDE_DIRS})
            target_link_libraries(subject_track PUBLIC orbis-core::orbiscore reframe_flatten
                PRIVATE orbis_paths opencv_core opencv_imgproc opencv_video opencv_dnn opencv_tracking)

            # tools/track_subject: the SubjectTracker CLI (compares trackers,
            # renders a follow-cam).
            add_executable(track_subject tools/track_subject/main.cpp)
            target_include_directories(track_subject PRIVATE src/stitch src/export
                ${OpenCV_INCLUDE_DIRS})
            target_link_libraries(track_subject PRIVATE stitch subject_track reframe_flatten
                nlohmann_json::nlohmann_json
                opencv_core opencv_imgproc opencv_imgcodecs)

            target_sources(orbis_app PRIVATE src/ui/SubjectTrackJob.cpp src/ui/SubjectTrackJob.h
                src/ui/SubjectTrackController.cpp src/ui/SubjectTrackController.h)
            target_link_libraries(orbis_app PUBLIC subject_track)
            target_compile_definitions(orbis_app PUBLIC ORBIS_REFRAME_HAVE_TRACKING)
        else()
            message(STATUS "OpenCV tracking/dnn/imgcodecs modules not found -- no subject tracking"
                " (libopencv-contrib-dev)")
        endif()

        # Per-clip gyro sync fine-tune in the app; without
        # OpenCV the app keeps the camera's timing.
        if(TARGET clip_sync)
            target_link_libraries(orbis_app PUBLIC clip_sync)
            target_compile_definitions(orbis_app PUBLIC ORBIS_REFRAME_HAVE_CLIP_SYNC)
        endif()
    endif()

else()
    message(STATUS "Skipping orbis-reframe and stitch — need the FFmpeg dev packages")
endif()

# --- tests/support/test_media: WAVs and short videos the tests write
# themselves (FFmpeg's MPEG-4 encoder), so no test needs footage.
if(FFMPEG_FOUND)
    add_library(test_media STATIC tests/support/TestMedia.cpp tests/support/TestMedia.h)
    target_include_directories(test_media PUBLIC tests)
    target_link_libraries(test_media PRIVATE PkgConfig::FFMPEG)

    # tests/support/FfmpegFaults: a test makes FFmpeg's reads, decodes,
    # allocations and writes fail through it. The linker sends the calls to its
    # stand-ins, in the test executable only.
    add_library(ffmpeg_faults STATIC tests/support/FfmpegFaults.cpp tests/support/FfmpegFaults.h)
    target_include_directories(ffmpeg_faults PUBLIC tests)
    target_link_libraries(ffmpeg_faults PRIVATE PkgConfig::FFMPEG)
    function(orbis_wrap_ffmpeg_faults target)
        target_link_libraries(${target} PRIVATE ffmpeg_faults)
        target_link_options(${target} PRIVATE
            "LINKER:--wrap=av_read_frame,--wrap=av_seek_frame,--wrap=avcodec_send_packet,--wrap=avcodec_receive_frame"
            "LINKER:--wrap=avcodec_alloc_context3,--wrap=avcodec_parameters_to_context,--wrap=av_packet_alloc,--wrap=av_frame_alloc,--wrap=av_buffer_ref"
            "LINKER:--wrap=sws_getContext,--wrap=sws_getCachedContext,--wrap=sws_init_context,--wrap=sws_scale,--wrap=sws_scale_frame"
            "LINKER:--wrap=avformat_new_stream,--wrap=av_frame_get_buffer,--wrap=av_frame_make_writable,--wrap=av_interleaved_write_frame,--wrap=avio_closep")
    endfunction()
endif()

# --- the src/core edit model's tests, one per area (tests/support/ModelTest.h
# is what they share). No FFmpeg / Vulkan dependency, so these build
# regardless of the block above. Run with `ctest` from the build dir (or
# the binaries directly).
foreach(model_test clip_item_test timeline_test timeline_tracks_test stabilization_test
        project_test color_lut_test pane_layout_test view_projection_test zip_reader_test
        telemetry_test open_range_test)
    add_executable(${model_test} tests/${model_test}.cpp tests/support/ModelTest.h)
    target_include_directories(${model_test} PRIVATE tests)
    target_link_libraries(${model_test} PRIVATE reframe_model)
    add_test(NAME ${model_test} COMMAND ${model_test})
endforeach()
# Makes its test zips with zlib.
target_link_libraries(zip_reader_test PRIVATE zip_reader ZLIB::ZLIB)

# The GPU choice's ranking on made-up device lists, and the real one on
# whatever this machine has.
add_executable(gpu_choice_test tests/gpu_choice_test.cpp)
target_link_libraries(gpu_choice_test PRIVATE gpu_choice orbiscore)
add_test(NAME gpu_choice_test COMMAND gpu_choice_test)

# The sound output on miniaudio's null device: pulls arrive, start / stop /
# reopen, the clock. No sound server needed.
add_executable(audio_output_test tests/audio_output_test.cpp)
target_link_libraries(audio_output_test PRIVATE audio_output Threads::Threads)
add_test(NAME audio_output_test COMMAND audio_output_test)

# Which model files the data paths count as usable (present, not empty).
add_executable(data_paths_test tests/data_paths_test.cpp)
target_link_libraries(data_paths_test PRIVATE orbis_paths)
add_test(NAME data_paths_test COMMAND data_paths_test)

# The playback controller's measure of a decoder that can't keep up.
add_executable(decode_pace_test tests/decode_pace_test.cpp src/ui/DecodePace.h)
target_include_directories(decode_pace_test PRIVATE src/ui)
add_test(NAME decode_pace_test COMMAND decode_pace_test)

# Help > User manual's link per version (release tag or main).
add_executable(user_manual_test tests/user_manual_test.cpp
    src/ui/UserManual.cpp src/ui/UserManual.h)
target_include_directories(user_manual_test PRIVATE src/ui)
target_link_libraries(user_manual_test PRIVATE Qt6::Core)
add_test(NAME user_manual_test COMMAND user_manual_test)

# The tests that need the app (FFmpeg) but not Qt Test.
if(TARGET orbis_app)
    # The privacy blur's data side against a synthetic plate scan.
    add_executable(privacy_blur_test tests/privacy_blur_test.cpp)
    target_link_libraries(privacy_blur_test PRIVATE orbis_app)
    add_test(NAME privacy_blur_test COMMAND privacy_blur_test)

    # The edit model as the renderers are handed it (mix, overlays, export
    # jobs, suggested file names).
    add_executable(render_jobs_test tests/render_jobs_test.cpp)
    target_link_libraries(render_jobs_test PRIVATE orbis_app)
    # The GoPro MAX sample clips, where they're there, for the motion
    # data read once for the stabilizers on real clips.
    add_test(NAME render_jobs_test COMMAND render_jobs_test
             ${CMAKE_CURRENT_SOURCE_DIR}/sample_footage)

    # The export's window (a part of the timeline) against the whole
    # export: the same frames and sound. Needs a hardware encoder (77,
    # skipped, without).
    add_executable(export_range_test tests/export_range_test.cpp)
    target_link_libraries(export_range_test PRIVATE orbis_app test_media PkgConfig::FFMPEG)
    add_test(NAME export_range_test COMMAND export_range_test)
    set_tests_properties(export_range_test PROPERTIES SKIP_RETURN_CODE 77)

    # A crossfade's layer borrowing playback's source of its clip and
    # handing it back (on a blank source: no GPU).
    add_executable(layer_lease_test tests/layer_lease_test.cpp)
    target_link_libraries(layer_lease_test PRIVATE orbis_app)
    add_test(NAME layer_lease_test COMMAND layer_lease_test)

    # A clip faster than the decoder: the clock waits for the picture.
    add_executable(playback_pace_test tests/playback_pace_test.cpp)
    target_link_libraries(playback_pace_test PRIVATE orbis_app)
    add_test(NAME playback_pace_test COMMAND playback_pace_test)

    # A clip at 16x exports every 16th frame of its 1x export. Needs a
    # hardware encoder (77, skipped, without).
    add_executable(speed_export_test tests/speed_export_test.cpp)
    target_link_libraries(speed_export_test PRIVATE orbis_app test_media PkgConfig::FFMPEG)
    add_test(NAME speed_export_test COMMAND speed_export_test)
    set_tests_properties(speed_export_test PROPERTIES SKIP_RETURN_CODE 77)

    # A 360 clip whose file ends early: its last picture held over a
    # frame of rounding, the export failed past that -- also for a part
    # of the timeline, which a part ending before the file does doesn't
    # set off. Needs a hardware encoder (77, skipped, without).
    add_executable(export_end_test tests/export_end_test.cpp)
    target_link_libraries(export_end_test PRIVATE orbis_app test_media PkgConfig::FFMPEG)
    target_include_directories(export_end_test PRIVATE lib/orbis-core/tests)
    add_test(NAME export_end_test COMMAND export_end_test)
    set_tests_properties(export_end_test PROPERTIES SKIP_RETURN_CODE 77)
endif()

# The theme's tokens, stylesheet template and icon tinting.
add_executable(theme_test tests/theme_test.cpp src/ui/Theme.cpp src/ui/Theme.h
    resources/resources.qrc)
set_target_properties(theme_test PROPERTIES AUTOMOC ON AUTORCC ON)
target_include_directories(theme_test PRIVATE src/ui)
target_link_libraries(theme_test PRIVATE Qt6::Widgets)
add_test(NAME theme_test COMMAND theme_test)

# Qt Test (QTest, QSignalSpy) is optional: the tests below use it, the ones
# above run without it.
find_package(Qt6 QUIET COMPONENTS Test)
if(Qt6Test_FOUND)
    # TimelineWidget mouse handling on the offscreen platform.
    add_executable(timeline_widget_test tests/timeline_widget_test.cpp
        src/ui/TimelineWidget.cpp src/ui/TimelineWidget.h
        src/ui/TimelineWidgetInput.cpp src/ui/TimelineWidgetLayout.h src/ui/TimelineWidgetPaint.cpp
        src/ui/Theme.cpp src/ui/Theme.h)
    set_target_properties(timeline_widget_test PROPERTIES AUTOMOC ON)
    target_include_directories(timeline_widget_test PRIVATE src/ui)
    target_link_libraries(timeline_widget_test PRIVATE reframe_model Qt6::Widgets Qt6::Test)
    # The standard library's checks on (a std::clamp with its bounds the
    # wrong way round aborts), as a release build doesn't.
    target_compile_definitions(timeline_widget_test PRIVATE _GLIBCXX_ASSERTIONS)
    add_test(NAME timeline_widget_test COMMAND timeline_widget_test)

    # The project library's start screen and New project dialog, found by
    # objectName (no GPU). Its cards' pictures come through `camera`.
    if(TARGET camera)
        add_executable(project_library_test tests/project_library_test.cpp
            src/ui/ProjectLibraryPage.cpp src/ui/ProjectLibraryPage.h
            src/ui/NewProjectDialog.cpp src/ui/NewProjectDialog.h
            src/ui/OutputSettingsEditor.cpp src/ui/OutputSettingsEditor.h
            src/ui/ClipThumbnail.cpp src/ui/ClipThumbnail.h
            src/ui/Theme.cpp src/ui/Theme.h
            resources/resources.qrc)
        set_target_properties(project_library_test PROPERTIES AUTOMOC ON AUTORCC ON)
        target_include_directories(project_library_test PRIVATE src/ui)
        target_link_libraries(project_library_test PRIVATE reframe_model camera Qt6::Widgets
            Qt6::Test)
        add_test(NAME project_library_test COMMAND project_library_test)
    endif()

    # The whole main window offscreen, without a GPU: no Vulkan instance and
    # stand-in clips (ClipBackend). Needs the app (FFmpeg).
    if(TARGET orbis_app)
        add_executable(main_window_test tests/main_window_test.cpp resources/resources.qrc)
        set_target_properties(main_window_test PROPERTIES AUTOMOC ON AUTORCC ON)
        target_link_libraries(main_window_test PRIVATE orbis_app test_media Qt6::Test ZLIB::ZLIB)
        add_test(NAME main_window_test COMMAND main_window_test)

        # The export dialog's Export row: the part or the whole timeline,
        # its × and From / To.
        add_executable(export_options_dialog_test tests/export_options_dialog_test.cpp)
        target_link_libraries(export_options_dialog_test PRIVATE orbis_app Qt6::Test)
        add_test(NAME export_options_dialog_test COMMAND export_options_dialog_test)
    endif()

    # The left sidebar and its Media tab (the media pool), found by
    # objectName (no GPU, no FFmpeg: no thumbnails).
    add_executable(media_pool_test tests/media_pool_test.cpp
        src/ui/MediaPoolPanel.cpp src/ui/MediaPoolPanel.h src/ui/DoubleClickToAddList.h
        src/ui/ThumbnailCache.cpp src/ui/ThumbnailCache.h
        src/ui/TabSidebar.cpp src/ui/TabSidebar.h
        src/ui/Theme.cpp src/ui/Theme.h
        resources/resources.qrc)
    set_target_properties(media_pool_test PROPERTIES AUTOMOC ON AUTORCC ON)
    target_include_directories(media_pool_test PRIVATE src/ui)
    target_link_libraries(media_pool_test PRIVATE reframe_model Qt6::Widgets Qt6::Test)
    add_test(NAME media_pool_test COMMAND media_pool_test)

    # The edit toolbar above the timeline, found by objectName (no GPU).
    add_executable(edit_toolbar_test tests/edit_toolbar_test.cpp
        src/ui/EditToolbar.cpp src/ui/EditToolbar.h
        src/ui/Theme.cpp src/ui/Theme.h
        resources/resources.qrc)
    set_target_properties(edit_toolbar_test PROPERTIES AUTOMOC ON AUTORCC ON)
    target_include_directories(edit_toolbar_test PRIVATE src/ui)
    target_link_libraries(edit_toolbar_test PRIVATE Qt6::Widgets Qt6::Test)
    add_test(NAME edit_toolbar_test COMMAND edit_toolbar_test)

    # The player bar under the viewport, found by objectName (no GPU).
    add_executable(player_bar_test tests/player_bar_test.cpp
        src/ui/PlayerBar.cpp src/ui/PlayerBar.h
        src/ui/Theme.cpp src/ui/Theme.h
        resources/resources.qrc)
    set_target_properties(player_bar_test PROPERTIES AUTOMOC ON AUTORCC ON)
    target_include_directories(player_bar_test PRIVATE src/ui)
    target_link_libraries(player_bar_test PRIVATE Qt6::Widgets Qt6::Test)
    add_test(NAME player_bar_test COMMAND player_bar_test)

endif()

# orbiscore::FisheyeDemux with a file per lens, on generated videos -- needs FFmpeg.
if(TARGET orbis-core::media)
    add_executable(lens_demuxer_test tests/lens_demuxer_test.cpp)
    target_link_libraries(lens_demuxer_test PRIVATE orbis-core::media test_media PkgConfig::FFMPEG gpu_choice)
    orbis_wrap_ffmpeg_faults(lens_demuxer_test)
    add_test(NAME lens_demuxer_test COMMAND lens_demuxer_test)
endif()

# stitch::SeamAnalysis, the depth-aware seam's per-clip store -- no GPU.
if(TARGET stitch)
    add_executable(seam_analysis_test tests/seam_analysis_test.cpp)
    target_link_libraries(seam_analysis_test PRIVATE stitch)
    add_test(NAME seam_analysis_test COMMAND seam_analysis_test)

    # stitch::DualFisheyeStitchSetup and the camera model's lens 1 turn -- no
    # GPU, no clip.
    add_executable(stitch_setup_test tests/stitch_setup_test.cpp)
    target_link_libraries(stitch_setup_test PRIVATE stitch)
    add_test(NAME stitch_setup_test COMMAND stitch_setup_test)
endif()

# camera::ReadClipMetadata on generated videos with synthetic trailers.
if(TARGET camera AND TARGET test_media)
    # The clip report on files written here (an X5 split take, an unknown
    # video), against tests/clip_report_golden.json for the camera's parts.
    add_executable(clip_report_test tests/clip_report_test.cpp)
    target_link_libraries(clip_report_test PRIVATE camera test_media)
    target_include_directories(clip_report_test PRIVATE lib/orbis-core/tests src/camera)
    target_compile_definitions(clip_report_test PRIVATE ORBIS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    # With the app: the measurements and pictures a report can add.
    if(TARGET orbis_app)
        target_link_libraries(clip_report_test PRIVATE orbis_app)
        target_include_directories(clip_report_test PRIVATE src/ui)
        target_compile_definitions(clip_report_test PRIVATE ORBIS_REPORT_EXTRAS)
    endif()
    add_test(NAME clip_report_test COMMAND clip_report_test)

    add_executable(camera_test tests/camera_test.cpp)
    # The stitch source too, for a seek that fails part-way (FfmpegFaults).
    target_link_libraries(camera_test PRIVATE camera stitch test_media PkgConfig::FFMPEG)
    orbis_wrap_ffmpeg_faults(camera_test)
    # support/TestTrailer.h (Insta360 trailers built record by record) is
    # the library's test helper.
    target_include_directories(camera_test PRIVATE lib/orbis-core/tests)
    # The sample footage, where it is there, for the readers' checks on
    # real clips.
    add_test(NAME camera_test COMMAND camera_test ${CMAKE_CURRENT_SOURCE_DIR}/sample_footage)
endif()

# orbiscore::AudioMixer on generated WAVs -- needs FFmpeg, like orbiscore_media.
if(TARGET orbis-core::media)
    add_executable(audio_mix_test tests/audio_mix_test.cpp)
    target_link_libraries(audio_mix_test PRIVATE orbis-core::media orbis_paths test_media
        PkgConfig::FFMPEG)
    orbis_wrap_ffmpeg_faults(audio_mix_test)
    add_test(NAME audio_mix_test COMMAND audio_mix_test)
    # The voice-mode checks need the model even when the source-tree fallback
    # is off (package builds, scripts/package.sh).
    set_tests_properties(audio_mix_test PROPERTIES ENVIRONMENT
        "ORBIS_DFN_MODEL_DIR=${CMAKE_CURRENT_SOURCE_DIR}/resources/models/deepfilternet3")
    # The voice model with its two decoders swapped isn't ready: a process of
    # its own, as the model loads once per process.
    add_test(NAME voice_model_ports_test COMMAND audio_mix_test --swapped-decoders)
    set_tests_properties(voice_model_ports_test PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT
        "ORBIS_DFN_MODEL_DIR=${CMAKE_CURRENT_SOURCE_DIR}/resources/models/deepfilternet3")
endif()

# The right sidebar (settings tabs and sections) and the Project settings
# dialog, found by objectName. Its Audio and Media information sections use
# orbiscore_media and camera (noise modes, the media probe's types), hence FFmpeg.
if(TARGET camera AND Qt6Test_FOUND)
    add_executable(settings_sidebar_test tests/settings_sidebar_test.cpp
        src/ui/SettingsSidebar.cpp src/ui/SettingsSidebar.h
        src/ui/SettingsPanel.cpp src/ui/SettingsPanel.h
        src/ui/TabSidebar.cpp src/ui/TabSidebar.h
        src/ui/panels/StitchingPanel.cpp src/ui/panels/StitchingPanel.h
        src/ui/panels/ReframePanel.cpp src/ui/panels/ReframePanel.h
        src/ui/panels/SplitScreenPanel.cpp src/ui/panels/SplitScreenPanel.h
        src/ui/panels/StabilizationPanel.cpp src/ui/panels/StabilizationPanel.h
        src/ui/panels/AudioPanel.cpp src/ui/panels/AudioPanel.h
        src/ui/panels/ColourPanel.cpp src/ui/panels/ColourPanel.h
        src/ui/panels/ClipEffectsPanel.cpp src/ui/panels/ClipEffectsPanel.h
        src/ui/panels/OverlayPanel.cpp src/ui/panels/OverlayPanel.h
        src/ui/panels/TitleTextPanel.cpp src/ui/panels/TitleTextPanel.h
        src/ui/panels/TitleLookPanel.cpp src/ui/panels/TitleLookPanel.h
        src/ui/panels/AnimationPanel.cpp src/ui/panels/AnimationPanel.h
        src/ui/panels/GaugePanel.cpp src/ui/panels/GaugePanel.h
        src/ui/panels/TransitionPanel.cpp src/ui/panels/TransitionPanel.h
        src/ui/panels/PrivacyPanel.cpp src/ui/panels/PrivacyPanel.h
        src/ui/panels/MediaInfoPanel.cpp src/ui/panels/MediaInfoPanel.h
        src/ui/ProjectSettingsDialog.cpp src/ui/ProjectSettingsDialog.h
        src/ui/OutputSettingsEditor.cpp src/ui/OutputSettingsEditor.h
        src/ui/Theme.cpp src/ui/Theme.h
        resources/resources.qrc)
    set_target_properties(settings_sidebar_test PROPERTIES AUTOMOC ON AUTORCC ON)
    target_include_directories(settings_sidebar_test PRIVATE src/ui)
    target_link_libraries(settings_sidebar_test PRIVATE reframe_model orbis-core::media camera
        Qt6::Widgets Qt6::Test)
    add_test(NAME settings_sidebar_test COMMAND settings_sidebar_test)
endif()

# The flat-video reader and the inset compositor on generated video.
if(TARGET reframe_flatten)
    add_executable(inset_test tests/inset_test.cpp)
    target_include_directories(inset_test PRIVATE src/core)
    target_link_libraries(inset_test PRIVATE reframe_flatten test_media)
    orbis_wrap_ffmpeg_faults(inset_test)
    add_test(NAME inset_test COMMAND inset_test)

    # The export's container timing: every frame written is shown (stream
    # duration and edit list cover the last frame); and a failed allocation,
    # write or close fails the export and leaves no file. Skipped (77) where
    # there's no hardware encoder.
    add_executable(flatten_writer_test tests/flatten_writer_test.cpp)
    target_link_libraries(flatten_writer_test PRIVATE reframe_flatten)
    orbis_wrap_ffmpeg_faults(flatten_writer_test)
    add_test(NAME flatten_writer_test COMMAND flatten_writer_test)
    set_tests_properties(flatten_writer_test PROPERTIES SKIP_RETURN_CODE 77)
endif()

# --- tests/vulkan_lut_test: the GPU colour LUT store on a real device (its
# own instance, no window). Skipped (77) where there's no Vulkan device.
add_executable(vulkan_lut_test tests/vulkan_lut_test.cpp)
target_link_libraries(vulkan_lut_test PRIVATE render_gpu_stitch gpu_choice)
add_test(NAME vulkan_lut_test COMMAND vulkan_lut_test)
set_tests_properties(vulkan_lut_test PROPERTIES SKIP_RETURN_CODE 77)

# --- tests/seam_flow_gpu_test: the new stitcher's seam flow on the GPU
# (seam_flow.comp) on synthetic strips, and against the CPU's DIS where
# OpenCV is there. Skipped (77) where there's no Vulkan device.
add_executable(seam_flow_gpu_test tests/seam_flow_gpu_test.cpp)
target_link_libraries(seam_flow_gpu_test PRIVATE render_gpu_stitch)
if(TARGET orbis-core::seam_flow)
    target_link_libraries(seam_flow_gpu_test PRIVATE orbis-core::seam_flow)
    target_compile_definitions(seam_flow_gpu_test PRIVATE ORBIS_SEAM_FLOW=1)
endif()
add_test(NAME seam_flow_gpu_test COMMAND seam_flow_gpu_test)
set_tests_properties(seam_flow_gpu_test PROPERTIES SKIP_RETURN_CODE 77)

# --- tests/stitch_gpu_test: the GPU stitch against the CPU's on synthetic
# lens pictures, for each lens model. Skipped (77) where there's no Vulkan
# device.
add_executable(stitch_gpu_test tests/stitch_gpu_test.cpp)
target_link_libraries(stitch_gpu_test PRIVATE render_gpu_stitch gpu_choice)
# The stitcher's fence waits, resets and submits go through the test's
# stand-ins, which count them and can cut a wait short.
target_link_options(stitch_gpu_test PRIVATE
    "LINKER:--wrap=vkWaitForFences,--wrap=vkResetFences,--wrap=vkResetCommandBuffer,--wrap=vkQueueSubmit")
add_test(NAME stitch_gpu_test COMMAND stitch_gpu_test)
set_tests_properties(stitch_gpu_test PROPERTIES SKIP_RETURN_CODE 77)

# The privacy blur's plate-scan data (lookup, spans, merge, cache file).
add_executable(privacy_test tests/privacy_test.cpp)
target_link_libraries(privacy_test PRIVATE privacy_data)
add_test(NAME privacy_test COMMAND privacy_test)

# Release packages are built with every feature (scripts/package.sh):
# fail here instead of quietly packaging an app without one.
option(ORBIS_REQUIRE_ALL_FEATURES "Fail if an optional feature's dependency is missing" OFF)
if(ORBIS_REQUIRE_ALL_FEATURES)
    set(missing "")
    if(NOT TARGET orbis-reframe)
        list(APPEND missing "the app itself (FFmpeg dev packages)")
    endif()
    if(NOT ONNXRUNTIME_INCLUDE_DIR)
        list(APPEND missing "voice modes (libonnxruntime-dev)")
    endif()
    if(NOT TARGET clip_sync)
        list(APPEND missing "gyro sync fine-tune (libopencv-dev)")
    endif()
    if(NOT TARGET lens_calibration)
        list(APPEND missing "lens calibration (libopencv-dev)")
    endif()
    if(NOT TARGET subject_track)
        list(APPEND missing "subject tracking (libopencv-contrib-dev)")
    endif()
    if(NOT TARGET privacy_scan)
        list(APPEND missing "plate scan (scripts/fetch_ncnn.sh)")
    endif()
    if(missing)
        list(JOIN missing ", " missing)
        message(FATAL_ERROR "ORBIS_REQUIRE_ALL_FEATURES: missing ${missing}")
    endif()
endif()

# Every Windows program carries the manifest: UTF-8 file names, Windows 10
# and newer (packaging/windows/orbis-reframe.manifest).
if(WIN32)
    function(orbis_windows_manifests dir)
        get_property(targets DIRECTORY ${dir} PROPERTY BUILDSYSTEM_TARGETS)
        foreach(t IN LISTS targets)
            get_target_property(type ${t} TYPE)
            if(type STREQUAL "EXECUTABLE")
                target_sources(${t} PRIVATE
                    ${CMAKE_CURRENT_SOURCE_DIR}/packaging/windows/manifest.rc)
            endif()
        endforeach()
        get_property(subdirs DIRECTORY ${dir} PROPERTY SUBDIRECTORIES)
        foreach(sub IN LISTS subdirs)
            orbis_windows_manifests(${sub})
        endforeach()
    endfunction()
    orbis_windows_manifests(${CMAKE_CURRENT_SOURCE_DIR})
endif()

include(cmake/Packaging.cmake)
