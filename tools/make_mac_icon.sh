#!/usr/bin/env bash
# Build a macOS .icns icon from a PNG logo (e.g. docs/images/logo.png) using
# macOS built-in Swift/AppKit, sips, and iconutil.
set -euo pipefail

if [ "$#" -ne 2 ]; then
  echo "Usage: $0 <input-logo.png> <output.icns>" >&2
  exit 1
fi

INPUT_PNG="$1"
OUTPUT_ICNS="$2"
WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/peggle2-icon.XXXXXX")"
trap 'rm -rf "${WORK_DIR}"' EXIT

BASE_PNG="${WORK_DIR}/base_1024.png"
ICONSET="${WORK_DIR}/Peggle2.iconset"
mkdir -p "${ICONSET}"

swift - "${INPUT_PNG}" "${BASE_PNG}" << 'SWIFT'
import AppKit
import Foundation

let args = CommandLine.arguments
guard args.count == 3, let logo = NSImage(contentsOfFile: args[1]) else {
    fputs("Failed to load input PNG\n", stderr)
    exit(1)
}
let size = 1024
guard let rep = NSBitmapImageRep(
    bitmapDataPlanes: nil,
    pixelsWide: size,
    pixelsHigh: size,
    bitsPerSample: 8,
    samplesPerPixel: 4,
    hasAlpha: true,
    isPlanar: false,
    colorSpaceName: .deviceRGB,
    bytesPerRow: 0,
    bitsPerPixel: 0
) else { exit(1) }
rep.size = NSSize(width: size, height: size)

NSGraphicsContext.saveGraphicsState()
guard let ctx = NSGraphicsContext(bitmapImageRep: rep) else { exit(1) }
NSGraphicsContext.current = ctx
ctx.imageInterpolation = .high

// Apple HIG macOS icon tile: 824x824 rounded square centered in 1024x1024
let tile = NSRect(x: 100, y: 100, width: 824, height: 824)
let radius: CGFloat = 185
let path = NSBezierPath(roundedRect: tile, xRadius: radius, yRadius: radius)

let shadow = NSShadow()
shadow.shadowColor = NSColor(calibratedWhite: 0.0, alpha: 0.28)
shadow.shadowOffset = NSSize(width: 0, height: -18)
shadow.shadowBlurRadius = 28
NSGraphicsContext.saveGraphicsState()
shadow.set()
NSColor(calibratedRed: 0.72, green: 0.88, blue: 0.98, alpha: 1.0).setFill()
path.fill()
NSGraphicsContext.restoreGraphicsState()

NSGraphicsContext.saveGraphicsState()
path.addClip()
if let grad = NSGradient(
    starting: NSColor(calibratedRed: 0.65, green: 0.84, blue: 0.96, alpha: 1.0),
    ending: NSColor(calibratedRed: 0.86, green: 0.94, blue: 0.99, alpha: 1.0)
) {
    grad.draw(in: tile, angle: 90)
}
let maxW: CGFloat = 740
let maxH: CGFloat = 700
let scale = min(maxW / logo.size.width, maxH / logo.size.height)
let drawW = logo.size.width * scale
let drawH = logo.size.height * scale
let drawRect = NSRect(
    x: tile.midX - drawW / 2.0,
    y: tile.midY - drawH / 2.0,
    width: drawW,
    height: drawH
)
logo.draw(in: drawRect, from: .zero, operation: .sourceOver, fraction: 1.0)
NSGraphicsContext.restoreGraphicsState()

NSColor(calibratedWhite: 1.0, alpha: 0.45).setStroke()
path.lineWidth = 6
path.stroke()

NSGraphicsContext.restoreGraphicsState()
guard let png = rep.representation(using: .png, properties: [:]) else { exit(1) }
try png.write(to: URL(fileURLWithPath: args[2]))
SWIFT

for spec in \
  "16 icon_16x16.png" \
  "32 icon_16x16@2x.png" \
  "32 icon_32x32.png" \
  "64 icon_32x32@2x.png" \
  "128 icon_128x128.png" \
  "256 icon_128x128@2x.png" \
  "256 icon_256x256.png" \
  "512 icon_256x256@2x.png" \
  "512 icon_512x512.png" \
  "1024 icon_512x512@2x.png"; do
  set -- $spec
  sips -z "$1" "$1" "${BASE_PNG}" --out "${ICONSET}/$2" >/dev/null
done

mkdir -p "$(dirname "${OUTPUT_ICNS}")"
iconutil -c icns "${ICONSET}" -o "${OUTPUT_ICNS}"
ls -lh "${OUTPUT_ICNS}"
