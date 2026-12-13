#pragma once

#include <string>

// Injects Google's Spherical Video V1 metadata (`uuid` box carrying the
// GSpherical RDF XML) into the video track of an MP4 container.
//
// FFmpeg's MP4 muxer writes Spherical Video V2 (`sv3d` / `st3d`) from stream
// side data, but does not emit the V1 `uuid` box that YouTube 360 and older
// spatial-media tools check. When `moov` sits at the end of the file (the
// normal output of FlattenWriter), only `moov` is rewritten in place without
// copying `mdat`.

namespace exportpipe {

// Appends the Spherical Video V1 `uuid` box (Spherical=true, Stitched=true,
// ProjectionType=equirectangular, StitchingSoftware=orbis-reframe) to the
// first video `trak` inside `moov` of `mp4Path`. Returns false with `err` on
// failure.
bool injectSphericalV1(const std::string &mp4Path, std::string &err);

} // namespace exportpipe
