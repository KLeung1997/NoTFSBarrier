// SPDX-License-Identifier: GPL-2.0-or-later
// Draws the NoTFSBarrier app icon with CoreGraphics and writes App/Assets.xcassets/AppIcon.appiconset.
// Run from the repo root:  swift scripts/make-icon.swift
import AppKit

func rgb(_ hex: UInt32, _ a: CGFloat = 1) -> CGColor {
    CGColor(srgbRed: CGFloat((hex >> 16) & 255) / 255, green: CGFloat((hex >> 8) & 255) / 255, blue: CGFloat(hex & 255) / 255, alpha: a)
}
func gradient(_ g: CGContext, _ top: UInt32, _ bottom: UInt32, from y1: CGFloat, to y0: CGFloat) {
    let gr = CGGradient(colorsSpace: CGColorSpace(name: CGColorSpace.sRGB), colors: [rgb(top), rgb(bottom)] as CFArray, locations: [0, 1])!
    g.drawLinearGradient(gr, start: CGPoint(x: 0, y: y1), end: CGPoint(x: 0, y: y0), options: [])
}
func rounded(_ r: CGRect, _ radius: CGFloat) -> CGPath {
    CGPath(roundedRect: r, cornerWidth: radius, cornerHeight: radius, transform: nil)
}

/// All coordinates are on a 1024 grid (origin bottom-left); `px` is the output size.
func draw(px: Int) -> Data {
    let g = CGContext(data: nil, width: px, height: px, bitsPerComponent: 8, bytesPerRow: 0,
                      space: CGColorSpace(name: CGColorSpace.sRGB)!, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
    g.scaleBy(x: CGFloat(px) / 1024, y: CGFloat(px) / 1024)
    let small = px <= 64   // fewer, heavier details where there are few pixels

    // Tile: the standard macOS 824-pt rounded square with its soft drop shadow.
    let tile = rounded(CGRect(x: 100, y: 100, width: 824, height: 824), 185)
    g.saveGState()
    g.setShadow(offset: CGSize(width: 0, height: -10), blur: 22, color: rgb(0x000000, 0.28))
    g.addPath(tile); g.setFillColor(rgb(0x363C47)); g.fillPath()
    g.restoreGState()
    g.saveGState(); g.addPath(tile); g.clip()
    gradient(g, 0x4A515E, 0x2B3039, from: 924, to: 100)
    g.restoreGState()
    g.addPath(rounded(CGRect(x: 101.5, y: 101.5, width: 821, height: 821), 183.5))
    g.setStrokeColor(rgb(0xFFFFFF, 0.10)); g.setLineWidth(3); g.strokePath()

    // Drive body.
    let body = small ? CGRect(x: 200, y: 316, width: 624, height: 392) : CGRect(x: 222, y: 342, width: 580, height: 340)
    let bodyPath = rounded(body, small ? 70 : 58)
    g.saveGState()
    g.setShadow(offset: CGSize(width: 0, height: -16), blur: 30, color: rgb(0x000000, 0.40))
    g.addPath(bodyPath); g.setFillColor(rgb(0xD5D8DD)); g.fillPath()
    g.restoreGState()
    g.saveGState(); g.addPath(bodyPath); g.clip()
    gradient(g, 0xF4F5F7, 0xB7BCC4, from: body.maxY, to: body.minY)
    if !small {
        // brushed aluminium: hairlines, barely there
        var y = body.minY
        var i = 0
        while y < body.maxY {
            g.setFillColor(i % 2 == 0 ? rgb(0xFFFFFF, 0.05) : rgb(0x000000, 0.03))
            g.fill(CGRect(x: body.minX, y: y, width: body.width, height: 1.5))
            y += 3; i += 1
        }
        // seam between lid and base, and a status light
        let seam = body.minY + 78
        g.setFillColor(rgb(0x000000, 0.16)); g.fill(CGRect(x: body.minX, y: seam, width: body.width, height: 3))
        g.setFillColor(rgb(0xFFFFFF, 0.55)); g.fill(CGRect(x: body.minX, y: seam - 3, width: body.width, height: 3))
        g.setFillColor(rgb(0x2A74D8)); g.fillEllipse(in: CGRect(x: body.maxX - 74, y: body.minY + 30, width: 20, height: 20))
    }
    g.restoreGState()
    g.addPath(rounded(body.insetBy(dx: 1.5, dy: 1.5), (small ? 70 : 58) - 1.5))
    g.setStrokeColor(rgb(0xFFFFFF, 0.65)); g.setLineWidth(3); g.strokePath()

    // Two opposing arrows: read and write.
    let cx = body.midX, cy = small ? body.midY : body.midY + 39
    var half: CGFloat = small ? 150 : 112, gap: CGFloat = small ? 66 : 46
    var head: CGFloat = small ? 58 : 40, w: CGFloat = small ? 46 : 28
    if px <= 16 { head = 44; w = 50; gap = 84; half = 170 }   // 16 px: two bars with a hint of a head, kept apart
    g.setStrokeColor(rgb(0x1F6BD3)); g.setLineWidth(w); g.setLineCap(.round); g.setLineJoin(.round)
    for dir in [CGFloat(1), -1] {
        let y = cy + dir * gap, tip = cx + dir * half, tail = cx - dir * half
        g.move(to: CGPoint(x: tail, y: y)); g.addLine(to: CGPoint(x: tip, y: y))
        g.move(to: CGPoint(x: tip - dir * head, y: y + head)); g.addLine(to: CGPoint(x: tip, y: y))
        g.addLine(to: CGPoint(x: tip - dir * head, y: y - head))
        g.strokePath()
    }
    return NSBitmapImageRep(cgImage: g.makeImage()!).representation(using: .png, properties: [:])!
}

let dir = URL(fileURLWithPath: "App/Assets.xcassets/AppIcon.appiconset")
try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
var images: [String] = []
for (pt, scale) in [(16, 1), (16, 2), (32, 1), (32, 2), (128, 1), (128, 2), (256, 1), (256, 2), (512, 1), (512, 2)] {
    let name = "icon_\(pt)x\(pt)\(scale == 2 ? "@2x" : "").png"
    try draw(px: pt * scale).write(to: dir.appendingPathComponent(name))
    images.append("    {\"idiom\":\"mac\",\"size\":\"\(pt)x\(pt)\",\"scale\":\"\(scale)x\",\"filename\":\"\(name)\"}")
}
try "{\n  \"images\": [\n\(images.joined(separator: ",\n"))\n  ],\n  \"info\": {\"author\":\"xcode\",\"version\":1}\n}\n"
    .write(to: dir.appendingPathComponent("Contents.json"), atomically: true, encoding: .utf8)
try "{\n  \"info\": {\"author\":\"xcode\",\"version\":1}\n}\n"
    .write(to: URL(fileURLWithPath: "App/Assets.xcassets/Contents.json"), atomically: true, encoding: .utf8)
print("wrote \(dir.path)")
