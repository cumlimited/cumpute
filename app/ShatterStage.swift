// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Metal
import QuartzCore
import SwiftUI
import simd

/// The pane of frosted glass over a stopped machine's picture, with the machine's name on it. It breaks when the machine starts and
/// flies together again when it stops.
struct FrostedPane: View {
    let name: String, detail: String
    let picture: NSImage
    let size: CGSize

    var body: some View {
        let k = size.width / 761
        ZStack(alignment: .bottomLeading) {
            if let soft = Self.soft(picture) { Image(nsImage: soft).resizable().interpolation(.high).scaledToFill().frame(width: size.width, height: size.height) }
            LinearGradient(colors: [Color(nsColor: LeakColor.hex(0x0C0A18)).opacity(0.42), Color(nsColor: LeakColor.hex(0x0C0A18)).opacity(0.12)], startPoint: .bottomLeading, endPoint: .topTrailing)
            VStack(alignment: .leading, spacing: 6 * k) {
                Text(name).font(.system(size: 83 * k, weight: .bold)).tracking(-3.6 * k).lineLimit(1).minimumScaleFactor(0.35)
                Text(detail).font(.system(size: max(12, 18 * k))).lineLimit(2).padding(.leading, 3 * k).monospacedDigit()
            }
            .foregroundStyle(LeakColor.white)
            .frame(width: max(0, size.width - 68 * k), alignment: .leading)
            .padding(.leading, 35 * k).padding(.bottom, 32 * k)
        }
        .frame(width: size.width, height: size.height)
        .clipShape(RoundedRectangle(cornerRadius: 10))
    }

    private static let cache: NSCache<NSImage, NSImage> = { let c = NSCache<NSImage, NSImage>(); c.countLimit = 6; return c }(), context = CIContext()
    /// The picture as it is seen through frosted glass.
    private static func soft(_ image: NSImage) -> NSImage? {
        if let done = cache.object(forKey: image) { return done }
        guard let cg = image.cgImage(forProposedRect: nil, context: nil, hints: nil), cg.width > 0 else { return nil }
        let k = 480 / CGFloat(cg.width), full = CGRect(x: 0, y: 0, width: 480, height: max(1, (CGFloat(cg.height) * k).rounded()))
        let small = CIImage(cgImage: cg).transformed(by: CGAffineTransform(scaleX: k, y: k))
        let blurred = small.clampedToExtent().applyingFilter("CIGaussianBlur", parameters: [kCIInputRadiusKey: 21])
            .applyingFilter("CIColorControls", parameters: [kCIInputSaturationKey: 1.6, kCIInputBrightnessKey: -0.06]).cropped(to: full)
        guard let out = context.createCGImage(blurred, from: full) else { return nil }
        let made = NSImage(cgImage: out, size: image.size)
        cache.setObject(made, forKey: image)
        return made
    }
}

/// What the glass in front of a machine shows; a new one is a new pane.
struct PaneFace: Equatable {
    var id: String, name: String, detail: String, picture: NSImage, screen: CGRect, window: CGSize, running: Bool
}

/// The see-through layer over the whole window in which the pane breaks. Everything is made ready while nothing moves: the pieces, their
/// whole flight and the pictures. Starting plays the flight, stopping plays it backwards.
final class ShatterStage: NSView {
    /// The flight is always that of a pane this wide, whatever the window's size, so it looks the same everywhere.
    private static let width: Float = 761, thickness: Float = 7
    private static let pace: Float = 0.43 // of the time in the simulation to the time on the wall
    private static let blur = 12           // pictures laid over each other for the blur of a frame, on a fast Mac
    private static let device = MTLCreateSystemDefaultDevice()
    private static let queue = device?.makeCommandQueue()

    /// One pane, ready to break.
    private struct Ready {
        let face: PaneFace, renderer: GlassRenderer, film: [[Pose]], behind: MTLTexture, front: MTLTexture
        let origin, window: SIMD2<Float>, pixels: CGSize, blur: Int
    }
    private var ready: Ready?
    private var asked: PaneFace?
    /// Tells the making of a pane that nobody wants any more to stop.
    private final class Order: @unchecked Sendable {
        private let lock = NSLock()
        private var gone = false
        var wanted: Bool { lock.lock(); defer { lock.unlock() }; return !gone }
        func drop() { lock.lock(); gone = true; lock.unlock() }
    }
    private var order: Order?
    private static let making = DispatchQueue(label: "shatter", qos: .utility) // one at a time
    private let room = DispatchSemaphore(value: 2) // frames under way: the window never waits for a busy GPU
    private var observers: [NSObjectProtocol] = []
    private var seed = UInt64.random(in: 1...1_000_000)

    private var at: Double = 0, forward = true
    private var link: CADisplayLink?
    private var last: CFTimeInterval = 0
    private var drawn: CFTimeInterval = 0 // when the last frame got through
    private var still = 0             // frames for which the first picture stays, until the window has changed beneath it
    private var changed: (() -> Void)? // the window shows the pane or not
    var manual = false                // the snapshot renderer: frames are drawn into a picture, on demand
    private var picture: CGImage?
    private var metal: CAMetalLayer? { layer as? CAMetalLayer }
    private(set) var playing = false

    override var isFlipped: Bool { true }
    override func hitTest(_ point: NSPoint) -> NSView? { nil }
    override func isAccessibilityElement() -> Bool { false }

    init(manual: Bool) {
        super.init(frame: .zero)
        self.manual = manual
        guard !manual else { return }
        let l = CAMetalLayer()
        l.device = Self.device; l.pixelFormat = .bgra8Unorm; l.isOpaque = false; l.colorspace = CGColorSpace(name: CGColorSpace.sRGB)
        l.isHidden = true
        layer = l; wantsLayer = true
    }
    required init?(coder: NSCoder) { fatalError() }
    deinit { observers.forEach(NotificationCenter.default.removeObserver); order?.drop() }

    override func viewWillMove(toWindow new: NSWindow?) {
        super.viewWillMove(toWindow: new)
        if window != nil { cancel(); order?.drop() } // the display link holds on to this view
        observers.forEach(NotificationCenter.default.removeObserver); observers = []
        guard let new, !manual else { return }
        func on(_ name: NSNotification.Name, _ act: @escaping (ShatterStage) -> Void) {
            observers.append(NotificationCenter.default.addObserver(forName: name, object: new, queue: .main) { [weak self] _ in if let self { act(self) } })
        }
        on(NSWindow.didChangeOcclusionStateNotification) { s in if s.ready == nil, let a = s.asked { s.prepare(a) } }
        for name in [NSWindow.didChangeScreenNotification, NSWindow.didChangeBackingPropertiesNotification] { // other dots, another rate
            on(name) { s in s.cancel(); s.order?.drop(); s.ready = nil; if let a = s.asked { s.prepare(a) } }
        }
    }

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        if window != nil, ready == nil, let asked { prepare(asked) }
    }

    /// Nothing will move any more: gives the memory back.
    func forget() { cancel(); order?.drop(); ready = nil; asked = nil }

    // MARK: Making ready

    /// Called whenever what the pane shows has changed and has been the same for a moment.
    func prepare(_ face: PaneFace) {
        asked = face
        // A running machine's pictures change all the time, and the pane it broke is the one that comes back.
        if let r = ready?.face, r == face || face.running && r.id == face.id && r.screen == face.screen && r.window == face.window { return }
        guard !manual, !playing, let window, window.occlusionState.contains(.visible) else { return }
        make(face, now: false)
    }

    private func make(_ face: PaneFace, now: Bool) {
        order?.drop()
        guard let device = Self.device, let queue = Self.queue, face.screen.width > 80, face.screen.height > 60, let (behind, front) = pictures(face) else { return }
        seed &+= 1
        let mine = Order(); order = mine
        let seed = seed, scale = window?.backingScaleFactor ?? 2, rate = Double(window?.screen?.maximumFramesPerSecond ?? 60)
        func work() -> Ready? {
            guard mine.wanted else { return nil }
            let k = Self.width / Float(face.screen.width), size = SIMD2<Float>(Self.width, Float(face.screen.height) * k)
            let origin = SIMD2<Float>(Float(face.screen.minX), Float(face.screen.minY)) * k, whole = SIMD2<Float>(Float(face.window.width), Float(face.window.height)) * k
            let hit = SIMD2<Float>(size.x * 0.434, size.y * 0.525)
            let mesh = Fracture.make(size: size, thickness: Self.thickness, hit: hit, seed: seed)
            let sim = ShardSim(mesh: mesh, size: size, hit: hit, seed: seed, floor: whole.y - origin.y + 92)
            var film = [sim.poses]
            while !sim.finished, film.count < 400, mine.wanted { sim.step(Self.pace / 120); film.append(sim.poses) }
            guard film.count > 2, mine.wanted, let renderer = GlassRenderer(device: device, mesh: mesh, paneSize: size),
                  let b = Self.texture(behind, device), let f = Self.texture(front, device) else { return nil }
            // A few frames nobody sees: the break must not wait for memory and shaders. How long they take tells what this Mac can do.
            var pixels = CGSize(width: (face.window.width * scale).rounded(), height: (face.window.height * scale).rounded())
            func draw(_ blur: Int) -> Double {
                let d = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: Int(pixels.width), height: Int(pixels.height), mipmapped: false)
                d.usage = .renderTarget; d.storageMode = .private
                guard let t = device.makeTexture(descriptor: d) else { return 1 }
                var best = 1.0
                for i in 0..<5 {
                    guard mine.wanted, let cb = queue.makeCommandBuffer() else { return best }
                    let x = Double(film.count) * 0.2 + Double(i)
                    renderer.draw(cb, to: t, background: b, pane: f, poses: Self.poses(film, x, x + 1, blur), paneOrigin: origin, windowSize: whole, time: 0.05)
                    cb.commit(); cb.waitUntilCompleted()
                    if cb.error == nil { best = min(best, cb.gpuEndTime - cb.gpuStartTime) }
                }
                return best
            }
            let room = 0.6 / rate
            var cost = draw(Self.blur)
            var blur = Self.blur
            if cost > room {
                blur = max(3, Int(Double(Self.blur) * room / cost))
                let left = cost * Double(blur) / Double(Self.blur)
                if left > room { let q = max(0.5, (room / left).squareRoot()); pixels = CGSize(width: (pixels.width * q).rounded(), height: (pixels.height * q).rounded()) }
                _ = draw(blur)
            }
            return Ready(face: face, renderer: renderer, film: film, behind: b, front: f, origin: origin, window: whole, pixels: pixels, blur: blur)
        }
        if now { ready = work(); return }
        Self.making.async { [weak self] in
            let made = work()
            DispatchQueue.main.async { if let self, mine.wanted, !self.playing { self.ready = made } }
        }
    }

    private static func texture(_ image: CGImage, _ device: MTLDevice) -> MTLTexture? {
        let d = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm_srgb, width: image.width, height: image.height, mipmapped: false)
        d.usage = .shaderRead
        guard let space = CGColorSpace(name: CGColorSpace.sRGB), let t = device.makeTexture(descriptor: d),
              let c = CGContext(data: nil, width: image.width, height: image.height, bitsPerComponent: 8, bytesPerRow: image.width * 4, space: space,
                                bitmapInfo: CGImageAlphaInfo.noneSkipFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue), let data = c.data else { return nil }
        c.draw(image, in: CGRect(x: 0, y: 0, width: image.width, height: image.height))
        t.replace(region: MTLRegionMake2D(0, 0, image.width, image.height), mipmapLevel: 0, withBytes: data, bytesPerRow: image.width * 4)
        return t
    }

    /// The window without the pane, and the pane.
    private func pictures(_ face: PaneFace) -> (behind: CGImage, front: CGImage)? {
        guard let view = window?.contentView, let space = CGColorSpace(name: CGColorSpace.sRGB), view.bounds.width > 0,
              // One dot to the point is enough: it is only seen through moving glass.
              let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: Int(view.bounds.width), pixelsHigh: Int(view.bounds.height), bitsPerSample: 8, samplesPerPixel: 4,
                                         hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)?.retagging(with: .sRGB) else { return nil }
        view.cacheDisplay(in: view.bounds, to: rep)
        let k = window?.backingScaleFactor ?? 2
        func canvas(_ size: CGSize, _ k: CGFloat) -> CGContext? {
            let c = CGContext(data: nil, width: Int(size.width * k), height: Int(size.height * k), bitsPerComponent: 8, bytesPerRow: 0, space: space, bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue)
            c?.scaleBy(x: k, y: k); c?.interpolationQuality = .high
            return c
        }
        guard let shot = rep.cgImage, let back = canvas(face.window, 1) else { return nil }
        // From the top of the window in the app, from the bottom here.
        let screen = CGRect(x: face.screen.minX, y: face.window.height - face.screen.maxY, width: face.screen.width, height: face.screen.height)
        let mine = convert(bounds, to: view), top = view.isFlipped ? mine.minY : view.bounds.height - mine.maxY
        back.draw(shot, in: CGRect(x: -mine.minX, y: face.window.height + top - view.bounds.height, width: view.bounds.width, height: view.bounds.height))
        back.saveGState()
        back.addPath(CGPath(roundedRect: screen, cornerWidth: 10, cornerHeight: 10, transform: nil)); back.clip()
        if let p = face.picture.cgImage(forProposedRect: nil, context: nil, hints: nil) {
            let s = max(screen.width / CGFloat(p.width), screen.height / CGFloat(p.height)), w = CGFloat(p.width) * s, h = CGFloat(p.height) * s
            back.draw(p, in: CGRect(x: screen.midX - w / 2, y: screen.midY - h / 2, width: w, height: h))
        }
        back.restoreGState()
        let art = ImageRenderer(content: FrostedPane(name: face.name, detail: face.detail, picture: face.picture, size: face.screen.size))
        art.scale = k
        guard let behind = back.makeImage(), let glass = art.cgImage, let front = canvas(face.screen.size, k) else { return nil }
        front.draw(behind, in: CGRect(x: -screen.minX, y: -screen.minY, width: face.window.width, height: face.window.height)) // what the round corners leave free
        front.draw(glass, in: CGRect(origin: .zero, size: face.screen.size))
        return front.makeImage().map { (behind, $0) }
    }

    // MARK: Playing

    /// Breaks the pane. `hide` is called when the window can take its own pane away. False if there is nothing ready to break.
    func shatter(_ id: String?, hide: @escaping () -> Void) -> Bool { play(id, forward: true, hide) }
    /// Puts it together again. `show` is called when it is whole.
    func mend(_ id: String?, show: @escaping () -> Void) -> Bool { play(id, forward: false, show) }

    private func play(_ id: String?, forward: Bool, _ change: @escaping () -> Void) -> Bool {
        if manual, let asked, ready?.face != asked { make(asked, now: true) }
        guard let ready, let id, ready.face.id == id, ready.face.screen == asked?.screen, ready.face.window == asked?.window else { cancel(); return false }
        let was = playing
        playing = true
        order?.drop() // the GPU is needed here
        if !was { at = forward ? 0 : Double(ready.film.count - 1) }
        if !was || self.forward != forward { still = 0 }
        self.forward = forward
        changed = change
        if was, forward, at > 0 { changed = nil; change() } // the window's own pane is away already
        if manual { return true }
        guard !was else { return true }
        metal?.drawableSize = ready.pixels
        last = 0; drawn = CACurrentMediaTime()
        let l = displayLink(target: self, selector: #selector(tick(_:)))
        l.preferredFrameRateRange = CAFrameRateRange(minimum: 60, maximum: 120, preferred: 120)
        l.add(to: .main, forMode: .common)
        link = l
        return true
    }

    func cancel() {
        link?.invalidate(); link = nil; playing = false
        if let metal, !metal.isHidden {
            CATransaction.begin(); CATransaction.setDisableActions(true); metal.isHidden = true; CATransaction.commit()
            metal.drawableSize = CGSize(width: 1, height: 1) // its frames take memory a machine can use
        }
        let left = changed; changed = nil
        if let left { DispatchQueue.main.async(execute: left) } // the window must not wait for a pane that never comes; and this can come in the middle of a layout
        if picture != nil { picture = nil; needsDisplay = true }
    }

    @objc private func tick(_ l: CADisplayLink) {
        let dt = last > 0 ? l.targetTimestamp - last : 1.0 / 120
        last = l.targetTimestamp
        step(min(0.05, max(0, dt)))
    }

    /// Moves the pieces on by this many seconds and draws them.
    func step(_ dt: Double) {
        guard let ready else { cancel(); return }
        let end = Double(ready.film.count - 1), from = at
        // Whole: this layer and the window show the same pane, one above the other, while the window takes its own away or brings it back.
        let handing = at == 0 && (!forward || still < 3)
        if !handing { at = forward ? min(end, at + dt * 120) : max(0, at - dt * 120 * (1.1 + 1.3 * (1 - at / end))) } // back: faster and faster
        if forward, at >= end { finish(); return }
        guard draw(ready, Self.poses(ready.film, from, at, ready.blur), Float(at / 120) * Self.pace) else {
            if !manual, CACurrentMediaTime() - drawn > 0.3 { finish() } // no room on the GPU, or a hidden window: go on without the glass
            return
        }
        drawn = CACurrentMediaTime()
        guard handing else { return }
        still += 1
        if still == (forward ? 2 : 1) { let c = changed; changed = nil; c?() }
        if !forward, still >= 4 { finish() }
    }

    private func finish() {
        let used = !forward, old = ready?.face
        cancel()
        if used { ready = nil } // the next one breaks another way
        // What came while the pieces flew. A stopped machine that is still down as running is about to be asked for again.
        if let asked, used ? !asked.running : old?.screen != asked.screen || old?.window != asked.window { ready = nil; prepare(asked) }
    }

    /// False if there was no room for a frame.
    private func draw(_ r: Ready, _ poses: [[Pose]], _ time: Float) -> Bool {
        guard let device = Self.device, let cb = Self.queue?.makeCommandBuffer() else { return false }
        func render(to t: MTLTexture) { r.renderer.draw(cb, to: t, background: r.behind, pane: r.front, poses: poses, paneOrigin: r.origin, windowSize: r.window, time: time) }
        if manual {
            let d = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: Int(r.pixels.width), height: Int(r.pixels.height), mipmapped: false)
            d.usage = .renderTarget; d.storageMode = .shared
            guard let t = device.makeTexture(descriptor: d) else { return false }
            render(to: t); cb.commit(); cb.waitUntilCompleted()
            guard let c = CGContext(data: nil, width: t.width, height: t.height, bitsPerComponent: 8, bytesPerRow: t.width * 4, space: CGColorSpace(name: CGColorSpace.sRGB)!,
                                    bitmapInfo: CGImageAlphaInfo.premultipliedFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue), let data = c.data else { return false }
            t.getBytes(data, bytesPerRow: t.width * 4, from: MTLRegionMake2D(0, 0, t.width, t.height), mipmapLevel: 0)
            picture = c.makeImage(); needsDisplay = true
            return true
        }
        guard let metal, room.wait(timeout: .now()) == .success else { return false }
        guard let drawable = metal.nextDrawable() else { room.signal(); return false }
        let room = room
        cb.addCompletedHandler { _ in room.signal() }
        render(to: drawable.texture)
        cb.present(drawable); cb.commit()
        if metal.isHidden { CATransaction.begin(); CATransaction.setDisableActions(true); metal.isHidden = false; CATransaction.commit() }
        return true
    }

    override func draw(_ dirtyRect: NSRect) {
        guard let picture, let c = NSGraphicsContext.current?.cgContext else { return }
        c.saveGState(); c.translateBy(x: 0, y: bounds.height); c.scaleBy(x: 1, y: -1); c.draw(picture, in: bounds); c.restoreGState()
    }

    /// The pieces across the time the shutter is open, the second half of the way from one place in the film to another.
    private static func poses(_ film: [[Pose]], _ from: Double, _ to: Double, _ n: Int) -> [[Pose]] {
        (0..<n).map { i in
            let x = min(Double(film.count - 1), max(0, from + (to - from) * (0.5 + 0.5 * Double(i) / Double(n)))), k = Int(x), f = Float(x - Double(k)), a = film[k]
            guard f > 0, k + 1 < film.count else { return a }
            return zip(a, film[k + 1]).map { Pose(position: $0.position + ($1.position - $0.position) * f, rotation: simd_slerp($0.rotation, $1.rotation, f), visible: $0.visible) }
        }
    }
}

struct ShatterLayer: NSViewRepresentable {
    let engine: LeakEngine
    func makeNSView(context: Context) -> ShatterStage { let v = ShatterStage(manual: engine.manual); engine.stage = v; return v }
    func updateNSView(_ v: ShatterStage, context: Context) {}
    static func dismantleNSView(_ v: ShatterStage, coordinator: ()) { DispatchQueue.main.async { v.forget() } } // not while the views are taken apart
}
