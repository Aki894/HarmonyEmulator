import Cocoa
import Metal
import QuartzCore

/// Metal-backed display view for HarmonyOS PC VM.
/// Supports:
/// - Default **Seamless Mode**: 1:1 absolute mouse coordinates over `AgentClient` (`hmos.agent0`),
///   transparent host cursor inside guest screen rect => ZERO double cursor, ZERO speed mismatch.
/// - Optional **Capture Mode** (`Ctrl+Option`): relative mouse lock via `CGAssociateMouseAndMouseCursorPosition(false)`
///   over RFB (`virtio-mouse-pci`).
/// - Full macOS `keyCode` -> XT scancode keyboard forwarding with optional `Cmd <-> Ctrl` mapping.
final class MetalDisplayView: NSView {
    let rfb: RFBClient
    let agent: AgentClient
    var qmpInput: QmpInputClient?

    var cmdToCtrl: Bool = true
    var fillBounds: Bool = false {
        didSet { drawFrame() }
    }
    var onModeChange: ((Bool) -> Void)? // true = captured, false = seamless
    var onFPSUpdate: ((Int) -> Void)?

    private(set) var isCaptured: Bool = false
    private(set) var guestWidth: Int = 1920
    private(set) var guestHeight: Int = 1200
    private var frameCount = 0
    private var fpsLastTime: CFTimeInterval = CACurrentMediaTime()
    private let renderQueue = DispatchQueue(label: "harmony.metal.render", qos: .userInitiated, autoreleaseFrequency: .workItem)
    private let drawLock = NSLock()
    private var drawScheduled = false
    private var mainUpdateScheduled = false
    private var pendingRect: SIMD4<Float>?
    private var pendingFrame = false

    private var metalLayer: CAMetalLayer!
    private var device: MTLDevice!
    private var commandQueue: MTLCommandQueue!
    private var pipelineState: MTLRenderPipelineState!
    private var samplerState: MTLSamplerState!
    private struct TextureSlot {
        var texture: MTLTexture?
        var dirtyRect = CGRect.null
        var inFlight = false
    }

    private let inFlightSemaphore = DispatchSemaphore(value: 2)
    private var textureSlots = [TextureSlot(), TextureSlot()]
    private var waitingForGPU = false
    private var framebuffer = Data()
    private var framebufferWidth = 0
    private var framebufferHeight = 0
    private var texturePixelFormat: MTLPixelFormat = .bgra8Unorm


    private var trackingArea: NSTrackingArea?
    private var invisibleCursor: NSCursor!
    private var currentHostCursor: NSCursor = .arrow
    private var cursorHidden = false
    private var mouseButtonsMask: UInt8 = 0
    private var lastGuestPos: (x: Int32, y: Int32) = (960, 540)
    private var lastCursorQueryTime: CFTimeInterval = 0

    override var acceptsFirstResponder: Bool { true }
    // Guest keyboard events use physical scancodes, so no host text input context is needed.
    override var inputContext: NSTextInputContext? { nil }
    override var isFlipped: Bool { true }

    private static let shaderSource = """
    #include <metal_stdlib>
    using namespace metal;
    struct VertexOut {
        float4 pos [[position]];
        float2 uv;
    };
    vertex VertexOut vs_main(uint vid [[vertex_id]], constant float4 *rect [[buffer(0)]]) {
        // Single oversized triangle covering the target rect with zero internal diagonal seam.
        float dx = rect->z - rect->x;
        float dy = rect->w - rect->y;
        float2 corners[3] = {
            float2(rect->x, rect->y),
            float2(rect->x + 2.0 * dx, rect->y),
            float2(rect->x, rect->y + 2.0 * dy)
        };
        float2 uvs[3] = {
            float2(0.0, 0.0),
            float2(2.0, 0.0),
            float2(0.0, 2.0)
        };
        VertexOut out;
        out.pos = float4(corners[vid], 0.0, 1.0);
        out.uv = uvs[vid];
        return out;
    }
    fragment float4 fs_main(VertexOut in [[stage_in]],
                            texture2d<float> tex [[texture(0)]],
                            sampler samp [[sampler(0)]]) {
        if (in.uv.x > 1.0 || in.uv.y > 1.0) discard_fragment();
        float4 c = tex.sample(samp, in.uv);
        return float4(c.rgb, 1.0);
    }
    """

    init(frame: NSRect, rfb: RFBClient, agent: AgentClient) {
        self.rfb = rfb
        self.agent = agent
        super.init(frame: frame)
        wantsLayer = true
        setupInvisibleCursor()
        setupMetal()
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    deinit {
        setCaptured(false)
        restoreHostCursor()
    }

    private func setupInvisibleCursor() {
        let img = NSImage(size: NSSize(width: 1, height: 1))
        img.lockFocus()
        NSColor.clear.setFill()
        NSRect(x: 0, y: 0, width: 1, height: 1).fill()
        img.unlockFocus()
        invisibleCursor = NSCursor(image: img, hotSpot: .zero)
    }

    private func setupMetal() {
        guard let dev = MTLCreateSystemDefaultDevice() else {
            fatalError("Metal device unavailable")
        }
        device = dev
        commandQueue = dev.makeCommandQueue()

        let layer = CAMetalLayer()
        layer.device = dev
        layer.pixelFormat = .bgra8Unorm
        layer.framebufferOnly = true
        layer.contentsScale = NSScreen.main?.backingScaleFactor ?? 2.0
        layer.backgroundColor = NSColor(calibratedWhite: 0.08, alpha: 1.0).cgColor
        self.layer = layer
        self.metalLayer = layer

        let lib = try! dev.makeLibrary(source: Self.shaderSource, options: nil)
        let desc = MTLRenderPipelineDescriptor()
        desc.vertexFunction = lib.makeFunction(name: "vs_main")
        desc.fragmentFunction = lib.makeFunction(name: "fs_main")
        desc.colorAttachments[0].pixelFormat = .bgra8Unorm
        pipelineState = try! dev.makeRenderPipelineState(descriptor: desc)

        let sdesc = MTLSamplerDescriptor()
        sdesc.minFilter = .linear
        sdesc.magFilter = .linear
        sdesc.sAddressMode = .clampToEdge
        sdesc.tAddressMode = .clampToEdge
        samplerState = dev.makeSamplerState(descriptor: sdesc)
    }

    private func allocateTexture(width: Int, height: Int, format: MTLPixelFormat) -> MTLTexture? {
        let tdesc = MTLTextureDescriptor.texture2DDescriptor(
            pixelFormat: format,
            width: max(1, width),
            height: max(1, height),
            mipmapped: false
        )
        tdesc.usage = [.shaderRead]
        return device.makeTexture(descriptor: tdesc)
    }

    func updateResolution(width: Int, height: Int) {
        guard width > 0, height > 0 else { return }
        guestWidth = width
        guestHeight = height
    }

    func uploadFramebuffer(_ ptr: UnsafePointer<UInt8>, width: Int, height: Int,
                           dirtyX: Int, dirtyY: Int, dirtyW: Int, dirtyH: Int,
                           isRGBA: Bool = false) {
        // Both clients deliver borrowed pointers. Keep a CPU snapshot and upload
        // accumulated dirty regions only to textures that the GPU has released.
        guard width > 0, height > 0 else { return }
        renderQueue.sync {
            let fmt: MTLPixelFormat = isRGBA ? .rgba8Unorm : .bgra8Unorm
            let needFull = framebufferWidth != width || framebufferHeight != height || fmt != texturePixelFormat
            if needFull {
                framebuffer = Data(count: width * height * 4)
                framebufferWidth = width
                framebufferHeight = height
                texturePixelFormat = fmt
            }
            let rx = needFull ? 0 : max(0, min(width - 1, dirtyX))
            let ry = needFull ? 0 : max(0, min(height - 1, dirtyY))
            let rw = needFull ? width : max(1, min(width - rx, dirtyW))
            let rh = needFull ? height : max(1, min(height - ry, dirtyH))
            framebuffer.withUnsafeMutableBytes { (bytes: UnsafeMutableRawBufferPointer) in
                for row in ry..<(ry + rh) {
                    let offset = (row * width + rx) * 4
                    memcpy(bytes.baseAddress!.advanced(by: offset), ptr.advanced(by: offset), rw * 4)
                }
            }
            let dirty = CGRect(x: rx, y: ry, width: rw, height: rh)
            for index in textureSlots.indices {
                textureSlots[index].dirtyRect = needFull ? dirty : textureSlots[index].dirtyRect.union(dirty)
            }

            drawLock.lock()
            pendingFrame = true
            let schedule = !mainUpdateScheduled
            mainUpdateScheduled = true
            drawLock.unlock()
            if schedule {
                DispatchQueue.main.async { [weak self] in
                    guard let self = self else { return }
                    self.drawLock.lock()
                    self.mainUpdateScheduled = false
                    self.drawLock.unlock()
                    self.drawFrame()
                }
            }
        }
    }

    override func setFrameSize(_ newSize: NSSize) {
        super.setFrameSize(newSize)
        let scale = window?.backingScaleFactor ?? NSScreen.main?.backingScaleFactor ?? 2.0
        guard metalLayer != nil else { return }
        metalLayer.contentsScale = scale
        metalLayer.drawableSize = CGSize(width: max(1, newSize.width * scale), height: max(1, newSize.height * scale))
        drawFrame()
    }

    override func viewDidChangeBackingProperties() {
        super.viewDidChangeBackingProperties()
        let scale = window?.backingScaleFactor ?? 2.0
        guard metalLayer != nil else { return }
        metalLayer.contentsScale = scale
        metalLayer.drawableSize = CGSize(width: max(1, bounds.width * scale), height: max(1, bounds.height * scale))
        drawFrame()
    }

    /// Aspect-preserving rect inside view bounds (or full bounds when fillBounds is enabled).
    func contentRect() -> NSRect {
        if fillBounds {
            return bounds
        }
        let vw = max(1, bounds.width)
        let vh = max(1, bounds.height)
        let gw = CGFloat(max(1, guestWidth))
        let gh = CGFloat(max(1, guestHeight))
        let scale = min(vw / gw, vh / gh)
        let dw = gw * scale
        let dh = gh * scale
        let dx = (vw - dw) * 0.5
        let dy = (vh - dh) * 0.5
        return NSRect(x: dx, y: dy, width: dw, height: dh)
    }

    private func drawFrame() {
        guard metalLayer != nil, let window = window, window.isVisible, !window.isMiniaturized else { return }
        let cr = contentRect()
        let vw = max(1, bounds.width)
        let vh = max(1, bounds.height)
        let rect = SIMD4<Float>(
            Float(cr.minX / vw * 2 - 1), Float(1 - cr.minY / vh * 2),
            Float(cr.maxX / vw * 2 - 1), Float(1 - cr.maxY / vh * 2)
        )
        drawLock.lock()
        pendingRect = rect
        let schedule = !drawScheduled
        drawScheduled = true
        drawLock.unlock()
        if schedule {
            renderQueue.async { [weak self] in self?.renderPending() }
        }
    }

    private func renderPending() {
        guard let slot = textureSlots.firstIndex(where: { !$0.inFlight }),
              inFlightSemaphore.wait(timeout: .now()) == .success else {
            waitingForGPU = true
            drawLock.lock()
            drawScheduled = false
            drawLock.unlock()
            return
        }
        drawLock.lock()
        let rect = pendingRect
        let newFrame = pendingFrame
        pendingRect = nil
        pendingFrame = false
        drawLock.unlock()

        if let rect = rect, render(rect, slot: slot, newFrame: newFrame) {
            textureSlots[slot].inFlight = true
        } else {
            inFlightSemaphore.signal()
        }

        drawLock.lock()
        let again = pendingRect != nil
        if !again { drawScheduled = false }
        drawLock.unlock()
        if again {
            renderQueue.async { [weak self] in self?.renderPending() }
        }
    }

    private func recordFrame() {
        let now = CACurrentMediaTime()
        if now - fpsLastTime > 2 {
            frameCount = 0
            fpsLastTime = now
        }
        frameCount += 1
        if now - fpsLastTime >= 1 {
            let fps = Int((Double(frameCount) / (now - fpsLastTime)).rounded())
            DispatchQueue.main.async { [weak self] in self?.onFPSUpdate?(fps) }
            frameCount = 0
            fpsLastTime = now
        }
    }

    func refreshDisplay() { drawFrame() }

    private func render(_ rect: SIMD4<Float>, slot: Int, newFrame: Bool) -> Bool {
        guard framebufferWidth > 0, framebufferHeight > 0 else { return false }
        let width = framebufferWidth
        let height = framebufferHeight
        if textureSlots[slot].texture?.width != width || textureSlots[slot].texture?.height != height ||
            textureSlots[slot].texture?.pixelFormat != texturePixelFormat {
            textureSlots[slot].texture = allocateTexture(width: width, height: height, format: texturePixelFormat)
            textureSlots[slot].dirtyRect = CGRect(x: 0, y: 0, width: width, height: height)
        }
        guard let tex = textureSlots[slot].texture,
              let drawable = metalLayer.nextDrawable(),
              let cmdBuf = commandQueue.makeCommandBuffer() else { return false }
        let dirty = textureSlots[slot].dirtyRect
        if !dirty.isNull {
            let x = Int(dirty.minX), y = Int(dirty.minY)
            framebuffer.withUnsafeBytes { (bytes: UnsafeRawBufferPointer) in
                tex.replace(region: MTLRegionMake2D(x, y, Int(dirty.width), Int(dirty.height)), mipmapLevel: 0,
                            withBytes: bytes.baseAddress!.advanced(by: (y * width + x) * 4), bytesPerRow: width * 4)
            }
            textureSlots[slot].dirtyRect = .null
        }
        var rectVec = rect

        let pass = MTLRenderPassDescriptor()
        pass.colorAttachments[0].texture = drawable.texture
        pass.colorAttachments[0].loadAction = .clear
        pass.colorAttachments[0].storeAction = .store
        pass.colorAttachments[0].clearColor = MTLClearColor(red: 0.08, green: 0.08, blue: 0.09, alpha: 1.0)

        guard let enc = cmdBuf.makeRenderCommandEncoder(descriptor: pass) else { return false }
        enc.setRenderPipelineState(pipelineState)
        enc.setVertexBytes(&rectVec, length: MemoryLayout<SIMD4<Float>>.size, index: 0)
        enc.setFragmentTexture(tex, index: 0)
        enc.setFragmentSamplerState(samplerState, index: 0)
        enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
        enc.endEncoding()

        cmdBuf.present(drawable)
        cmdBuf.addCompletedHandler { [weak self, inFlightSemaphore] buffer in
            inFlightSemaphore.signal()
            guard let self = self else { return }
            let completed = buffer.status == .completed
            self.renderQueue.async { [weak self] in
                guard let self = self else { return }
                self.textureSlots[slot].inFlight = false
                if completed && newFrame { self.recordFrame() }
                if self.waitingForGPU {
                    self.waitingForGPU = false
                    self.renderPending()
                }
            }
        }
        cmdBuf.commit()
        return true
    }

    // MARK: - Tracking & Cursor Control

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let ta = trackingArea { removeTrackingArea(ta) }
        let opts: NSTrackingArea.Options = [.activeInKeyWindow, .mouseMoved, .mouseEnteredAndExited, .inVisibleRect]
        let ta = NSTrackingArea(rect: bounds, options: opts, owner: self, userInfo: nil)
        addTrackingArea(ta)
        trackingArea = ta
    }

    func setCaptured(_ captured: Bool) {
        guard isCaptured != captured else { return }
        isCaptured = captured
        if captured {
            agent.sendCursorVisible(true)
            CGAssociateMouseAndMouseCursorPosition(0)
            NSCursor.hide()
        } else {
            CGAssociateMouseAndMouseCursorPosition(1)
            NSCursor.unhide()
            if agent.isReady {
                agent.sendCursorVisible(false)
            }
        }
        onModeChange?(captured)
    }

    private func hideHostCursor() {
        // Seamless mode uses native 120Hz macOS hardware cursor for zero-latency feel.
        // Guest soft cursor is hidden via agent.sendCursorVisible(false).
        if !agent.isReady && !cursorHidden && !isCaptured {
            invisibleCursor.set()
            cursorHidden = true
        }
    }

    func applyGuestCursorStyle(_ style: Int) {
        let next: NSCursor
        switch style {
        case 5, 22: next = .resizeLeftRight
        case 6, 23: next = .resizeUpDown
        case 13, 40: next = .crosshair
        case 17: next = .closedHand
        case 18: next = .openHand
        case 19: next = .pointingHand
        case 26, 39: next = .iBeam
        default: next = .arrow
        }
        currentHostCursor = next
        if !cursorHidden && !isCaptured && agent.isReady {
            next.set()
        }
    }

    private func restoreHostCursor() {
        if cursorHidden {
            currentHostCursor.set()
            cursorHidden = false
        }
    }

    private func mapToGuest(_ event: NSEvent) -> (x: Int32, y: Int32, inside: Bool) {
        let p = convert(event.locationInWindow, from: nil)
        let cr = contentRect()
        let inside = cr.contains(p)
        let nx = max(0.0, min(1.0, (p.x - cr.minX) / max(1.0, cr.width)))
        let ny = max(0.0, min(1.0, (p.y - cr.minY) / max(1.0, cr.height)))
        let gx = Int32((nx * CGFloat(max(1, guestWidth - 1))).rounded())
        let gy = Int32((ny * CGFloat(max(1, guestHeight - 1))).rounded())
        return (gx, gy, inside)
    }

    override func mouseExited(with event: NSEvent) {
        restoreHostCursor()
    }

    override func mouseMoved(with event: NSEvent) {
        handleMotion(event)
    }

    override func mouseDragged(with event: NSEvent) {
        handleMotion(event)
    }

    override func rightMouseDragged(with event: NSEvent) {
        handleMotion(event)
    }

    override func otherMouseDragged(with event: NSEvent) {
        handleMotion(event)
    }

    private func handleMotion(_ event: NSEvent) {
        if isCaptured {
            let rx = max(0, min(guestWidth - 1, Int(lastGuestPos.x) + Int(event.deltaX)))
            let ry = max(0, min(guestHeight - 1, Int(lastGuestPos.y) + Int(event.deltaY)))
            lastGuestPos = (Int32(rx), Int32(ry))
            rfb.sendPointerEvent(buttons: mouseButtonsMask, x: UInt16(rx), y: UInt16(ry))
            return
        }

        let (gx, gy, inside) = mapToGuest(event)
        lastGuestPos = (gx, gy)
        if inside && agent.isReady {
            restoreHostCursor()
            agent.sendMove(x: gx, y: gy)
            let now = CACurrentMediaTime()
            if now - lastCursorQueryTime >= 0.12 {
                lastCursorQueryTime = now
                agent.queryCursorStyle()
            }
        } else {
            restoreHostCursor()
            if inside {
                // Fallback to RFB if agent is not ready
                rfb.sendPointerEvent(buttons: mouseButtonsMask, x: UInt16(gx), y: UInt16(gy))
            }
        }
    }

    override func mouseDown(with event: NSEvent) {
        if window?.firstResponder !== self { window?.makeFirstResponder(self) }
        handleButton(event, agentBtn: 0, rfbMask: 0x01, down: true)
    }
    override func mouseUp(with event: NSEvent) {
        handleButton(event, agentBtn: 0, rfbMask: 0x01, down: false)
    }
    override func rightMouseDown(with event: NSEvent) {
        handleButton(event, agentBtn: 2, rfbMask: 0x04, down: true)
    }
    override func rightMouseUp(with event: NSEvent) {
        handleButton(event, agentBtn: 2, rfbMask: 0x04, down: false)
    }
    override func otherMouseDown(with event: NSEvent) {
        handleButton(event, agentBtn: 1, rfbMask: 0x02, down: true)
    }
    override func otherMouseUp(with event: NSEvent) {
        handleButton(event, agentBtn: 1, rfbMask: 0x02, down: false)
    }

    private func handleButton(_ event: NSEvent, agentBtn: Int, rfbMask: UInt8, down: Bool) {
        if down {
            mouseButtonsMask |= rfbMask
        } else {
            mouseButtonsMask &= ~rfbMask
        }
        if isCaptured {
            rfb.sendPointerEvent(buttons: mouseButtonsMask, x: UInt16(lastGuestPos.x), y: UInt16(lastGuestPos.y))
            return
        }
        let (gx, gy, inside) = mapToGuest(event)
        lastGuestPos = (gx, gy)
        if inside && agent.isReady {
            agent.sendButton(x: gx, y: gy, button: agentBtn, down: down)
        } else if inside {
            rfb.sendPointerEvent(buttons: mouseButtonsMask, x: UInt16(gx), y: UInt16(gy))
        }
    }

    private var isTrackpadScrolling = false
    private var scrollAccumX: CGFloat = 0
    private var scrollAccumY: CGFloat = 0

    override func scrollWheel(with event: NSEvent) {
        let (gx, gy, inside) = mapToGuest(event)
        if !isCaptured && !inside { return }
        guard agent.isReady else { return }

        if !event.hasPreciseScrollingDeltas {
            // Discrete mouse wheel: 1 notch = standard 15.0 OHOS axis units (encoded x10 = 150)
            let dy = Int16(max(-1200, min(1200, Int((-event.scrollingDeltaY * 150.0).rounded()))))
            let dx = Int16(max(-1200, min(1200, Int((-event.scrollingDeltaX * 150.0).rounded()))))
            if dx != 0 || dy != 0 {
                agent.sendScroll(x: gx, y: gy, dx: dx, dy: dy, phase: 0)
            }
            return
        }

        // Trackpad smooth scrolling:
        // Base scale: 0.45 OHOS axis unit per macOS pt (~33 pt ≈ 1 wheel notch = 15.0 axis units),
        // with gentle progressive acceleration for long pages. Values are encoded x10 into Int16.
        let rawY = -event.scrollingDeltaY
        let rawX = -event.scrollingDeltaX
        let gainY = 1.0 + min(1.2, abs(rawY) / 25.0)
        let gainX = 1.0 + min(1.2, abs(rawX) / 25.0)
        scrollAccumY += rawY * 4.5 * gainY
        scrollAccumX += rawX * 4.5 * gainX

        let isEnd = event.phase.contains(.ended) || event.phase.contains(.cancelled)
        let isMomentumEnd = event.momentumPhase.contains(.ended) || event.momentumPhase.contains(.cancelled)

        if isMomentumEnd || (isEnd && event.momentumPhase == []) {
            if isTrackpadScrolling {
                let dy = Int16(max(-1200, min(1200, Int(scrollAccumY.rounded()))))
                let dx = Int16(max(-1200, min(1200, Int(scrollAccumX.rounded()))))
                if dx != 0 || dy != 0 {
                    agent.sendScroll(x: gx, y: gy, dx: dx, dy: dy, phase: 2)
                }
                agent.sendScroll(x: gx, y: gy, dx: 0, dy: 0, phase: 3)
                isTrackpadScrolling = false
            }
            scrollAccumX = 0
            scrollAccumY = 0
            return
        }

        let dyInt = Int(scrollAccumY.rounded(.towardZero))
        let dxInt = Int(scrollAccumX.rounded(.towardZero))
        if dyInt == 0 && dxInt == 0 {
            if !isTrackpadScrolling && (event.phase.contains(.began) || event.momentumPhase.contains(.began)) {
                isTrackpadScrolling = true
                agent.sendScroll(x: gx, y: gy, dx: 0, dy: 0, phase: 1)
            }
            return
        }

        scrollAccumY -= CGFloat(dyInt)
        scrollAccumX -= CGFloat(dxInt)
        let dy = Int16(max(-1200, min(1200, dyInt)))
        let dx = Int16(max(-1200, min(1200, dxInt)))

        let phase: UInt8
        if !isTrackpadScrolling {
            isTrackpadScrolling = true
            phase = 1
        } else {
            phase = 2
        }
        agent.sendScroll(x: gx, y: gy, dx: dx, dy: dy, phase: phase)
    }

    // MARK: - Keyboard (macOS keyCode -> XT Scancode via QEMU Extended Key Event)

    override func keyDown(with event: NSEvent) {
        if event.isARepeat && (event.keyCode == 55 || event.keyCode == 54) { return }
        if let (xt, ks) = Self.mapKey(event.keyCode) {
            if let qmp = qmpInput {
                qmp.sendKey(down: true, xtKeycode: xt)
            } else {
                rfb.sendExtendedKeyEvent(down: true, keysym: ks, xtKeycode: xt)
            }
        }
    }

    override func keyUp(with event: NSEvent) {
        if let (xt, ks) = Self.mapKey(event.keyCode) {
            if let qmp = qmpInput {
                qmp.sendKey(down: false, xtKeycode: xt)
            } else {
                rfb.sendExtendedKeyEvent(down: false, keysym: ks, xtKeycode: xt)
            }
        }
    }

    private var lastFlags: NSEvent.ModifierFlags = []

    override func flagsChanged(with event: NSEvent) {
        let flags = event.modifierFlags
        // Ctrl+Option toggles Capture Mode (just like Parallels Desktop release combo)
        if flags.contains(.control) && flags.contains(.option) &&
            !(lastFlags.contains(.control) && lastFlags.contains(.option)) {
            setCaptured(!isCaptured)
            lastFlags = flags
            return
        }

        let kc = event.keyCode
        let isDown: Bool
        switch kc {
        case 56, 60: isDown = flags.contains(.shift)
        case 59, 62: isDown = flags.contains(.control)
        case 58, 61: isDown = flags.contains(.option)
        case 55, 54: isDown = flags.contains(.command)
        case 57:     isDown = flags.contains(.capsLock)
        default:     lastFlags = flags; return
        }
        lastFlags = flags

        var mapped = kc
        if cmdToCtrl && (kc == 55 || kc == 54) {
            mapped = (kc == 55) ? 59 : 62 // Map Cmd -> Ctrl
        }
        if let (xt, ks) = Self.mapKey(mapped) {
            if let qmp = qmpInput {
                qmp.sendKey(down: isDown, xtKeycode: xt)
            } else {
                rfb.sendExtendedKeyEvent(down: isDown, keysym: ks, xtKeycode: xt)
            }
        }
    }

    // Complete macOS virtual keyCode -> (QEMU XT scancode, X11 keysym) table
    private static func mapKey(_ kc: UInt16) -> (UInt32, UInt32)? {
        switch kc {
        case 0:  return (0x1e, 0x61) // a
        case 1:  return (0x1f, 0x73) // s
        case 2:  return (0x20, 0x64) // d
        case 3:  return (0x21, 0x66) // f
        case 4:  return (0x23, 0x68) // h
        case 5:  return (0x22, 0x67) // g
        case 6:  return (0x2c, 0x7a) // z
        case 7:  return (0x2d, 0x78) // x
        case 8:  return (0x2e, 0x63) // c
        case 9:  return (0x2f, 0x76) // v
        case 11: return (0x30, 0x62) // b
        case 12: return (0x10, 0x71) // q
        case 13: return (0x11, 0x77) // w
        case 14: return (0x12, 0x65) // e
        case 15: return (0x13, 0x72) // r
        case 16: return (0x15, 0x79) // y
        case 17: return (0x14, 0x74) // t
        case 18: return (0x02, 0x31) // 1
        case 19: return (0x03, 0x32) // 2
        case 20: return (0x04, 0x33) // 3
        case 21: return (0x05, 0x34) // 4
        case 22: return (0x07, 0x36) // 6
        case 23: return (0x06, 0x35) // 5
        case 24: return (0x0d, 0x3d) // =
        case 25: return (0x0a, 0x39) // 9
        case 26: return (0x08, 0x37) // 7
        case 27: return (0x0c, 0x2d) // -
        case 28: return (0x09, 0x38) // 8
        case 29: return (0x0b, 0x30) // 0
        case 30: return (0x1b, 0x5d) // ]
        case 31: return (0x18, 0x6f) // o
        case 32: return (0x16, 0x75) // u
        case 33: return (0x1a, 0x5b) // [
        case 34: return (0x17, 0x69) // i
        case 35: return (0x19, 0x70) // p
        case 36: return (0x1c, 0xff0d) // Return
        case 37: return (0x26, 0x6c) // l
        case 38: return (0x24, 0x6a) // j
        case 39: return (0x28, 0x27) // '
        case 40: return (0x25, 0x6b) // k
        case 41: return (0x27, 0x3b) // ;
        case 42: return (0x2b, 0x5c) // \
        case 43: return (0x33, 0x2c) // ,
        case 44: return (0x35, 0x2f) // /
        case 45: return (0x31, 0x6e) // n
        case 46: return (0x32, 0x6d) // m
        case 47: return (0x34, 0x2e) // .
        case 48: return (0x0f, 0xff09) // Tab
        case 49: return (0x39, 0x20) // Space
        case 50: return (0x29, 0x60) // `
        case 51: return (0x0e, 0xff08) // Backspace
        case 53: return (0x01, 0xff1b) // Escape
        case 54: return (0xdc, 0xffec) // Right Super
        case 55: return (0xdb, 0xffeb) // Left Super
        case 56: return (0x2a, 0xffe1) // Left Shift
        case 57: return (0x3a, 0xffe5) // Caps Lock
        case 58: return (0x38, 0xffe9) // Left Alt
        case 59: return (0x1d, 0xffe3) // Left Ctrl
        case 60: return (0x36, 0xffe2) // Right Shift
        case 61: return (0xb8, 0xffea) // Right Alt
        case 62: return (0x9d, 0xffe4) // Right Ctrl
        case 123: return (0xcb, 0xff51) // Left
        case 124: return (0xcd, 0xff53) // Right
        case 125: return (0xd0, 0xff54) // Down
        case 126: return (0xc8, 0xff52) // Up
        case 117: return (0xd3, 0xffff) // Delete
        case 115: return (0xc7, 0xff50) // Home
        case 119: return (0xcf, 0xff57) // End
        case 116: return (0xc9, 0xff55) // Page Up
        case 121: return (0xd1, 0xff56) // Page Down
        case 122: return (0x3b, 0xffbe) // F1
        case 120: return (0x3c, 0xffbf) // F2
        case 99:  return (0x3d, 0xffc0) // F3
        case 118: return (0x3e, 0xffc1) // F4
        case 96:  return (0x3f, 0xffc2) // F5
        case 97:  return (0x40, 0xffc3) // F6
        case 98:  return (0x41, 0xffc4) // F7
        case 100: return (0x42, 0xffc5) // F8
        case 101: return (0x43, 0xffc6) // F9
        case 109: return (0x44, 0xffc7) // F10
        case 103: return (0x57, 0xffc8) // F11
        case 111: return (0x58, 0xffc9) // F12
        default: return nil
        }
    }
}
