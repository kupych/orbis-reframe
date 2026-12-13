#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Headless, resumable 360 equirectangular render (+ optional upload) queue
# wrapping build/reframe_export. Designed for unattended / overnight runs.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

OUT_DIR="./equirect_out"
SIZE="5760x2880"
BITRATE="100000"
STAB="horizon"
BIT_DEPTH="8"
LENS_GUARD="auto"
AUDIO=1
AUDIO_STREAM="default"
AUDIO_BITRATE="192"
REFRAME_BIN="${REPO_DIR}/build/reframe_export"
UPLOAD_CMD=""
FORCE=0
DRY_RUN=0
EXTRA_ARGS=()
INPUTS=()

usage() {
    cat <<'EOF'
Usage: batch_equirect.sh [options] <file-or-dir>...

Headless, resumable 360 equirectangular render (+ optional upload) queue
wrapping build/reframe_export.

Chaptered Insta360 recordings (e.g. VID_*_00_003.insv + VID_*_00_004.insv) are
automatically deduplicated so only the first chapter is queued; reframe_export
joins all chapters seamlessly. LRV_* proxies and *_10_*.insv second-lens files
are skipped when scanning directories.

Options:
  --out-dir DIR           Output directory (default: ./equirect_out)
  --size WxH              2:1 output resolution (default: 5760x2880)
  --bitrate KBPS          Video bitrate in kbps (default: 100000)
  --stab MODE             off | lean | horizon | direction (default: horizon)
  --bit-depth 8|10        Output bit depth (default: 8)
  --lens-guard G          auto | none | standard | premium (default: auto)
  --audio-stream S        default | all | N (default: default)
  --audio-bitrate KBPS    AAC audio bitrate in kbps (default: 192)
  --no-audio              Omit audio track
  --bin PATH              Path to reframe_export (default: <repo>/build/reframe_export)
  --upload-cmd CMD        Shell command run after each successful render.
                          Receives rendered MP4 as "$1" ($OUT_FILE) and source
                          clip as "$2" ($SRC_FILE). Writes <name>.uploaded on
                          success so re-runs skip already-uploaded files.
  --force                 Re-render even if the final .mp4 already exists
  --dry-run               Print queued clips and commands without running
  --extra ARG             Pass an extra argument to reframe_export (repeatable)
  -h, --help              Show this help

Examples:
  # Overnight render of all .insv clips in ~/Videos (horizon lock + audio):
  scripts/batch_equirect.sh --out-dir ~/Videos/360_exports ~/Videos

  # Render and rsync each finished MP4 to a server:
  scripts/batch_equirect.sh --out-dir ~/Videos/360_exports \
    --upload-cmd 'rsync -avP "$1" user@hetzner:/srv/360/' ~/Videos

  # Run detached overnight in tmux or nohup:
  nohup scripts/batch_equirect.sh --out-dir ~/Videos/360_exports ~/Videos \
    > ~/Videos/360_exports/batch.log 2>&1 &
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --out-dir) OUT_DIR="$2"; shift 2 ;;
        --size) SIZE="$2"; shift 2 ;;
        --bitrate) BITRATE="$2"; shift 2 ;;
        --stab) STAB="$2"; shift 2 ;;
        --bit-depth) BIT_DEPTH="$2"; shift 2 ;;
        --lens-guard) LENS_GUARD="$2"; shift 2 ;;
        --audio-stream) AUDIO=1; AUDIO_STREAM="$2"; shift 2 ;;
        --audio-bitrate) AUDIO_BITRATE="$2"; shift 2 ;;
        --no-audio) AUDIO=0; shift ;;
        --bin) REFRAME_BIN="$2"; shift 2 ;;
        --upload-cmd) UPLOAD_CMD="$2"; shift 2 ;;
        --force) FORCE=1; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
        --extra) EXTRA_ARGS+=("$2"); shift 2 ;;
        -h|--help) usage; exit 0 ;;
        --) shift; while [[ $# -gt 0 ]]; do INPUTS+=("$1"); shift; done ;;
        -*) echo "error: unknown option: $1" >&2; usage >&2; exit 2 ;;
        *) INPUTS+=("$1"); shift ;;
    esac
done

if [[ ${#INPUTS[@]} -eq 0 ]]; then
    echo "error: no input files or directories given" >&2
    usage >&2
    exit 2
fi

if [[ ! -x "$REFRAME_BIN" ]]; then
    echo "error: reframe_export binary not found or not executable: $REFRAME_BIN" >&2
    echo "Build it first with: cmake --build build --target reframe_export" >&2
    exit 1
fi

# Collect candidate clip paths from files and directories (non-recursive per dir).
CANDIDATES=()
for item in "${INPUTS[@]}"; do
    if [[ -d "$item" ]]; then
        while IFS= read -r -d '' f; do
            CANDIDATES+=("$f")
        done < <(find "$item" -maxdepth 1 -type f \( -iname '*.insv' -o -iname '*.osv' -o -iname '*.360' \) -print0 | sort -z)
    elif [[ -f "$item" ]]; then
        CANDIDATES+=("$item")
    else
        echo "warning: skipping missing path: $item" >&2
    fi
done

if [[ ${#CANDIDATES[@]} -eq 0 ]]; then
    echo "error: no 360 clip files (.insv, .osv, .360) found" >&2
    exit 1
fi

# Deduplicate chaptered Insta360 recordings (e.g. VID_20261212_142220_00_003.insv
# and VID_20261212_142220_00_004.insv) so only the first chapter is queued, and
# skip LRV_* proxies and *_10_*.insv second-lens files.
QUEUE=()
SKIPPED_CHAPTERS=()
declare -A SEEN_TAKE=()

# Sort candidates lexicographically so the lowest chapter number comes first.
mapfile -t SORTED_CANDIDATES < <(printf '%s\n' "${CANDIDATES[@]}" | LC_ALL=C sort -u)

for path in "${SORTED_CANDIDATES[@]}"; do
    dir="$(dirname "$path")"
    base="$(basename "$path")"
    lower="${base,,}"

    if [[ "$lower" == lrv_* ]]; then
        continue
    fi
    if [[ "$base" =~ ^(VID|PRO_VID)_[0-9]{8}_[0-9]{6}_10_[0-9]+\.(insv|INSV)$ ]]; then
        continue
    fi
    if [[ "$base" =~ ^((VID|PRO_VID)_[0-9]{8}_[0-9]{6}_00)_[0-9]+\.(insv|INSV)$ ]]; then
        take_key="${dir}/${BASH_REMATCH[1]}"
        if [[ -n "${SEEN_TAKE[$take_key]:-}" ]]; then
            SKIPPED_CHAPTERS+=("$base -> joined via $(basename "${SEEN_TAKE[$take_key]}")")
            continue
        fi
        SEEN_TAKE["$take_key"]="$path"
    fi
    QUEUE+=("$path")
done

echo "Queued ${#QUEUE[@]} take(s) -> ${OUT_DIR}"
if [[ ${#SKIPPED_CHAPTERS[@]} -gt 0 ]]; then
    for s in "${SKIPPED_CHAPTERS[@]}"; do
        echo "  [chapter] $s"
    done
fi

CURRENT_PART=""
cleanup() {
    if [[ -n "$CURRENT_PART" && -f "$CURRENT_PART" ]]; then
        echo ""
        echo "Interrupted; removing incomplete file: $CURRENT_PART" >&2
        rm -f "$CURRENT_PART"
    fi
    exit 130
}
trap cleanup INT TERM

if [[ $DRY_RUN -eq 0 ]]; then
    mkdir -p "$OUT_DIR/logs"
fi

rendered=0
skipped=0
uploaded=0
failed=0
idx=0

for src in "${QUEUE[@]}"; do
    idx=$((idx + 1))
    base="$(basename "$src")"
    stem="${base%.*}"
    out_mp4="${OUT_DIR}/${stem}.mp4"
    part_mp4="${OUT_DIR}/${stem}.part.mp4"
    done_upload="${OUT_DIR}/${stem}.uploaded"
    log_file="${OUT_DIR}/logs/${stem}.log"

    cmd=(
        "$REFRAME_BIN"
        "$src"
        "$part_mp4"
        --equirect
        --size "$SIZE"
        --bitrate "$BITRATE"
        --stab "$STAB"
        --bit-depth "$BIT_DEPTH"
        --lens-guard "$LENS_GUARD"
    )
    if [[ $AUDIO -eq 1 ]]; then
        cmd+=(--audio --audio-stream "$AUDIO_STREAM" --audio-bitrate "$AUDIO_BITRATE")
    fi
    if [[ ${#EXTRA_ARGS[@]} -gt 0 ]]; then
        cmd+=("${EXTRA_ARGS[@]}")
    fi

    echo ""
    echo "=== [$idx/${#QUEUE[@]}] $base ==="

    if [[ $FORCE -eq 0 && -f "$out_mp4" ]]; then
        echo "  render: skipped (already exists: $out_mp4)"
        skipped=$((skipped + 1))
    elif [[ $DRY_RUN -eq 1 ]]; then
        printf '  render: '
        printf '%q ' "${cmd[@]}"
        printf '&& mv -f %q %q\n' "$part_mp4" "$out_mp4"
    else
        rm -f "$part_mp4"
        CURRENT_PART="$part_mp4"
        start_ts="$(date +%s)"
        echo "  start:  $(date '+%Y-%m-%d %H:%M:%S') (log: $log_file)"
        if "${cmd[@]}" 2>&1 | tee "$log_file"; then
            mv -f "$part_mp4" "$out_mp4"
            CURRENT_PART=""
            elapsed=$(( $(date +%s) - start_ts ))
            size_hr="$(du -h "$out_mp4" | cut -f1)"
            echo "  done:   $out_mp4 ($size_hr in ${elapsed}s)"
            rendered=$((rendered + 1))
        else
            rm -f "$part_mp4"
            CURRENT_PART=""
            echo "  FAILED: $src (see $log_file)" >&2
            failed=$((failed + 1))
            continue
        fi
    fi

    if [[ -n "$UPLOAD_CMD" ]]; then
        if [[ $FORCE -eq 0 && -f "$done_upload" ]]; then
            echo "  upload: skipped (marker exists: $done_upload)"
        elif [[ $DRY_RUN -eq 1 ]]; then
            echo "  upload: OUT_FILE=$(printf '%q' "$out_mp4") SRC_FILE=$(printf '%q' "$src") bash -c $(printf '%q' "$UPLOAD_CMD") _ $(printf '%q' "$out_mp4") $(printf '%q' "$src")"
        else
            echo "  upload: running hook for $out_mp4"
            if OUT_FILE="$out_mp4" SRC_FILE="$src" bash -c "$UPLOAD_CMD" _ "$out_mp4" "$src"; then
                date -Iseconds > "$done_upload"
                uploaded=$((uploaded + 1))
                echo "  upload: done"
            else
                echo "  FAILED upload: $out_mp4" >&2
                failed=$((failed + 1))
            fi
        fi
    fi
done

echo ""
echo "Summary: rendered=${rendered} skipped=${skipped} uploaded=${uploaded} failed=${failed}"
[[ $failed -eq 0 ]]
