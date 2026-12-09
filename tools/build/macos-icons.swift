// Render the BreadMix loaf and mixing faders without a display or asset tools.
import CoreGraphics
import Foundation
import ImageIO

let args = CommandLine.arguments
let iconset = URL(fileURLWithPath: args[1], isDirectory: true)
let status = URL(fileURLWithPath: args[2])

func color(_ r: CGFloat, _ g: CGFloat, _ b: CGFloat) -> CGColor {
    CGColor(red: r, green: g, blue: b, alpha: 1)
}

func draw(size: Int, template: Bool) -> CGImage {
    let context = CGContext(data: nil, width: size, height: size, bitsPerComponent: 8,
                            bytesPerRow: 0, space: CGColorSpace(name: CGColorSpace.sRGB)!,
                            bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
    context.scaleBy(x: CGFloat(size) / 100, y: CGFloat(size) / 100)
    let ink = color(0.10, 0.08, 0.17)
    if !template {
        let tile = CGPath(roundedRect: CGRect(x: 5, y: 5, width: 90, height: 90),
                          cornerWidth: 21, cornerHeight: 21, transform: nil)
        context.saveGState()
        context.addPath(tile)
        context.clip()
        let gradient = CGGradient(colorsSpace: CGColorSpace(name: CGColorSpace.sRGB),
                                  colors: [ink, color(0.28, 0.20, 0.48)] as CFArray,
                                  locations: [0, 1])!
        context.drawLinearGradient(gradient, start: CGPoint(x: 18, y: 8),
                                   end: CGPoint(x: 80, y: 92), options: [.drawsBeforeStartLocation, .drawsAfterEndLocation])
        context.restoreGState()
        context.translateBy(x: 12, y: 11)
        context.scaleBy(x: 0.76, y: 0.76)
    }

    let loaf = CGMutablePath()
    loaf.move(to: CGPoint(x: 23, y: 16))
    loaf.addQuadCurve(to: CGPoint(x: 14, y: 26), control: CGPoint(x: 14, y: 16))
    loaf.addLine(to: CGPoint(x: 14, y: 52))
    loaf.addCurve(to: CGPoint(x: 50, y: 84), control1: CGPoint(x: -8, y: 74), control2: CGPoint(x: 28, y: 84))
    loaf.addCurve(to: CGPoint(x: 86, y: 52), control1: CGPoint(x: 72, y: 84), control2: CGPoint(x: 108, y: 74))
    loaf.addLine(to: CGPoint(x: 86, y: 26))
    loaf.addQuadCurve(to: CGPoint(x: 77, y: 16), control: CGPoint(x: 86, y: 16))
    loaf.closeSubpath()
    context.setFillColor(template ? color(0, 0, 0) : color(1, 0.73, 0.43))
    context.addPath(loaf)
    context.fillPath()

    // Cut the faders through the template alpha so both menu-bar appearances work.
    if template { context.setBlendMode(.clear) }
    context.setStrokeColor(ink)
    context.setFillColor(ink)
    context.setLineWidth(5)
    context.setLineCap(.round)
    let faders: [(CGFloat, CGFloat)] = [(31, 43), (50, 59), (69, 49)]
    for (x, y) in faders {
        context.move(to: CGPoint(x: x, y: 31))
        context.addLine(to: CGPoint(x: x, y: 65))
        context.strokePath()
        context.addPath(CGPath(roundedRect: CGRect(x: x - 7, y: y - 4, width: 14, height: 8),
                               cornerWidth: 3, cornerHeight: 3, transform: nil))
        context.fillPath()
    }
    return context.makeImage()!
}

func write(_ image: CGImage, to url: URL) {
    let dest = CGImageDestinationCreateWithURL(url as CFURL, "public.png" as CFString, 1, nil)!
    CGImageDestinationAddImage(dest, image, nil)
    precondition(CGImageDestinationFinalize(dest), "Could not write \(url.path)")
}

for side in [16, 32, 128, 256, 512] {
    for scale in [1, 2] {
        let name = "icon_\(side)x\(side)\(scale == 2 ? "@2x" : "").png"
        write(draw(size: side * scale, template: false), to: iconset.appendingPathComponent(name))
    }
}
write(draw(size: 36, template: true), to: status)
