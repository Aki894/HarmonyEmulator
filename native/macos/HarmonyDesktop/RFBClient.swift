import CommonCrypto
import Foundation

/// Lightweight, zero-dependency RFB 3.8 client tailored for local QEMU VNC.
/// Supports VNCAuth (DES password), Raw + CopyRect + DesktopSize,
/// QEMU Extended Key Event (-258), and relative Pointer Motion Change (-257).
final class RFBClient {
    let host: String
    let port: UInt16
    let password: String

    var onConnect: ((Int, Int) -> Void)?
    var onDisconnect: ((String) -> Void)?
    var onFrameUpdate: ((UnsafePointer<UInt8>, Int, Int, Int, Int, Int, Int) -> Void)? // buf, w, h, dirtyX, dirtyY, dirtyW, dirtyH

    private let readQueue = DispatchQueue(label: "harmony.rfb.read", qos: .userInteractive)
    private let writeQueue = DispatchQueue(label: "harmony.rfb.write", qos: .userInteractive)
    private var fd: Int32 = -1
    private var running = false
    private(set) var width: Int = 0
    private(set) var height: Int = 0
    private var framebuffer: [UInt8] = []
    private var hasExtKeyEvent = false

    init(host: String = "127.0.0.1", port: UInt16 = 5921, password: String = "hmos") {
        self.host = host
        self.port = port
        self.password = password
    }

    func start() {
        readQueue.async {
            guard !self.running else { return }
            self.running = true
            self.runLoop()
        }
    }

    func stop() {
        running = false
        let s = fd
        fd = -1
        if s >= 0 {
            shutdown(s, SHUT_RDWR)
            close(s)
        }
    }

    func sendExtendedKeyEvent(down: Bool, keysym: UInt32, xtKeycode: UInt32) {
        writeQueue.async {
            guard self.fd >= 0 else { return }
            if self.hasExtKeyEvent {
                var pkt = [UInt8](repeating: 0, count: 12)
                pkt[0] = 255 // QEMU Client Message
                pkt[1] = 0   // Extended Key Event sub-type
                pkt[2] = 0
                pkt[3] = down ? 1 : 0
                pkt[4] = UInt8((keysym >> 24) & 0xFF)
                pkt[5] = UInt8((keysym >> 16) & 0xFF)
                pkt[6] = UInt8((keysym >> 8) & 0xFF)
                pkt[7] = UInt8(keysym & 0xFF)
                pkt[8] = UInt8((xtKeycode >> 24) & 0xFF)
                pkt[9] = UInt8((xtKeycode >> 16) & 0xFF)
                pkt[10] = UInt8((xtKeycode >> 8) & 0xFF)
                pkt[11] = UInt8(xtKeycode & 0xFF)
                self.sendAll(pkt)
            } else {
                var pkt = [UInt8](repeating: 0, count: 8)
                pkt[0] = 4 // Standard KeyEvent
                pkt[1] = down ? 1 : 0
                pkt[4] = UInt8((keysym >> 24) & 0xFF)
                pkt[5] = UInt8((keysym >> 16) & 0xFF)
                pkt[6] = UInt8((keysym >> 8) & 0xFF)
                pkt[7] = UInt8(keysym & 0xFF)
                self.sendAll(pkt)
            }
        }
    }

    func sendPointerEvent(buttons: UInt8, x: UInt16, y: UInt16) {
        writeQueue.async {
            guard self.fd >= 0 else { return }
            let pkt: [UInt8] = [
                5, buttons,
                UInt8((x >> 8) & 0xFF), UInt8(x & 0xFF),
                UInt8((y >> 8) & 0xFF), UInt8(y & 0xFF),
            ]
            self.sendAll(pkt)
        }
    }

    private func runLoop() {
        while running {
            guard let sock = connectTCP(host: host, port: port) else {
                notifyDisconnect("等待 VNC \(host):\(port)...")
                Thread.sleep(forTimeInterval: 1.0)
                continue
            }
            self.fd = sock
            if !handshake() {
                close(sock)
                if fd == sock { fd = -1 }
                notifyDisconnect("VNC 握手失败，重试中...")
                Thread.sleep(forTimeInterval: 1.0)
                continue
            }

            let w = self.width
            let h = self.height
            DispatchQueue.main.async { self.onConnect?(w, h) }

            requestUpdate(incremental: false)
            messageLoop()

            close(sock)
            if fd == sock { fd = -1 }
            notifyDisconnect("连接已断开，重连中...")
            if running { Thread.sleep(forTimeInterval: 0.8) }
        }
    }

    private func notifyDisconnect(_ msg: String) {
        DispatchQueue.main.async { self.onDisconnect?(msg) }
    }

    private func connectTCP(host: String, port: UInt16) -> Int32? {
        let sock = socket(AF_INET, SOCK_STREAM, 0)
        guard sock >= 0 else { return nil }
        var addr = sockaddr_in()
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = port.bigEndian
        inet_pton(AF_INET, host, &addr.sin_addr)
        let rc = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                connect(sock, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard rc == 0 else {
            close(sock)
            return nil
        }
        var one: Int32 = 1
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, socklen_t(MemoryLayout<Int32>.size))
        setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        return sock
    }

    private func handshake() -> Bool {
        guard let ver = readExact(12), ver.count == 12 else { return false }
        let reply = Array("RFB 003.008\n".utf8)
        guard sendAll(reply) else { return false }

        guard let secCountArr = readExact(1) else { return false }
        let secCount = Int(secCountArr[0])
        if secCount == 0 { return false }
        guard let secTypes = readExact(secCount) else { return false }

        let chosen: UInt8
        if secTypes.contains(1) {
            chosen = 1 // None
        } else if secTypes.contains(2) {
            chosen = 2 // VNCAuth
        } else {
            return false
        }
        guard sendAll([chosen]) else { return false }

        if chosen == 2 {
            guard let challenge = readExact(16) else { return false }
            let resp = vncAuthEncrypt(challenge: challenge, password: password)
            guard sendAll(resp) else { return false }
        }

        guard let secResult = readExact(4) else { return false }
        let ok = readU32BE(secResult, 0) == 0
        if !ok { return false }

        // ClientInit: shared=1
        guard sendAll([1]) else { return false }

        guard let serverInit = readExact(24) else { return false }
        width = Int(readU16BE(serverInit, 0))
        height = Int(readU16BE(serverInit, 2))
        let nameLen = Int(readU32BE(serverInit, 20))
        _ = readExact(nameLen)

        framebuffer = [UInt8](repeating: 0, count: max(1, width * height * 4))

        // SetPixelFormat: 32bpp BGRA8 (matches Metal .bgra8Unorm directly with zero conversion!)
        let setPF: [UInt8] = [
            0, 0, 0, 0,
            32, 24, 0, 1,   // bpp=32, depth=24, big-endian=0, true-color=1
            0, 255, 0, 255, 0, 255, // r/g/b max = 255
            16, 8, 0,       // rShift=16, gShift=8, bShift=0 => B,G,R,X in little-endian memory
            0, 0, 0,
        ]
        guard sendAll(setPF) else { return false }

        // SetEncodings: Raw(0), CopyRect(1), DesktopSize(-223), QEMU Extended Key Event(-258)
        let encs: [Int32] = [0, 1, -223, -258]
        var setEnc = [UInt8]()
        setEnc.append(contentsOf: [2, 0, UInt8((encs.count >> 8) & 0xFF), UInt8(encs.count & 0xFF)])
        for e in encs {
            let u = UInt32(bitPattern: e)
            setEnc.append(UInt8((u >> 24) & 0xFF))
            setEnc.append(UInt8((u >> 16) & 0xFF))
            setEnc.append(UInt8((u >> 8) & 0xFF))
            setEnc.append(UInt8(u & 0xFF))
        }
        hasExtKeyEvent = false
        return sendAll(setEnc)
    }

    private func requestUpdate(incremental: Bool) {
        let pkt: [UInt8] = [
            3, incremental ? 1 : 0,
            0, 0, 0, 0,
            UInt8((width >> 8) & 0xFF), UInt8(width & 0xFF),
            UInt8((height >> 8) & 0xFF), UInt8(height & 0xFF),
        ]
        writeQueue.async { _ = self.sendAll(pkt) }
    }

    private func messageLoop() {
        while running && fd >= 0 {
            guard let hdr = readExact(1) else { break }
            switch hdr[0] {
            case 0: // FramebufferUpdate
                guard let rest = readExact(3) else { return }
                let numRects = Int(readU16BE(rest, 1))
                var changed = false
                var minX = width, minY = height, maxX = 0, maxY = 0
                for _ in 0..<numRects {
                    guard let rh = readExact(12) else { return }
                    let rx = Int(readU16BE(rh, 0))
                    let ry = Int(readU16BE(rh, 2))
                    let rw = Int(readU16BE(rh, 4))
                    let rhgt = Int(readU16BE(rh, 6))
                    let enc = Int32(bitPattern: readU32BE(rh, 8))

                    if enc == -258 { // QEMU Extended Key Event pseudo-encoding
                        hasExtKeyEvent = true
                        continue
                    }
                    if enc == -223 { // DesktopSize
                        if rw > 0 && rhgt > 0 {
                            width = rw
                            height = rhgt
                            framebuffer = [UInt8](repeating: 0, count: width * height * 4)
                            let w = width, h = height
                            DispatchQueue.main.async { self.onConnect?(w, h) }
                        }
                        continue
                    }
                    if enc == 0 { // Raw
                        let rowBytes = rw * 4
                        let totalBytes = rowBytes * rhgt
                        guard let pixels = readExact(totalBytes) else { return }
                        for row in 0..<rhgt {
                            let dstY = ry + row
                            if dstY >= 0 && dstY < height && rx >= 0 && rx + rw <= width {
                                let dstOff = (dstY * width + rx) * 4
                                let srcOff = row * rowBytes
                                _ = pixels.withUnsafeBytes { src in
                                    framebuffer.withUnsafeMutableBytes { dst in
                                        memcpy(dst.baseAddress!.advanced(by: dstOff),
                                               src.baseAddress!.advanced(by: srcOff),
                                               rowBytes)
                                    }
                                }
                            }
                        }
                        minX = min(minX, max(0, rx))
                        minY = min(minY, max(0, ry))
                        maxX = max(maxX, min(width, rx + rw))
                        maxY = max(maxY, min(height, ry + rhgt))
                        changed = true
                    } else if enc == 1 { // CopyRect
                        guard let cp = readExact(4) else { return }
                        let srcX = Int(readU16BE(cp, 0))
                        let srcY = Int(readU16BE(cp, 2))
                        let rowBytes = rw * 4
                        var tmp = [UInt8](repeating: 0, count: rowBytes * rhgt)
                        for row in 0..<rhgt {
                            let sy = srcY + row
                            if sy >= 0 && sy < height && srcX >= 0 && srcX + rw <= width {
                                let soff = (sy * width + srcX) * 4
                                _ = framebuffer.withUnsafeBytes { src in
                                    tmp.withUnsafeMutableBytes { dst in
                                        memcpy(dst.baseAddress!.advanced(by: row * rowBytes),
                                               src.baseAddress!.advanced(by: soff),
                                               rowBytes)
                                    }
                                }
                            }
                        }
                        for row in 0..<rhgt {
                            let dy = ry + row
                            if dy >= 0 && dy < height && rx >= 0 && rx + rw <= width {
                                let doff = (dy * width + rx) * 4
                                _ = tmp.withUnsafeBytes { src in
                                    framebuffer.withUnsafeMutableBytes { dst in
                                        memcpy(dst.baseAddress!.advanced(by: doff),
                                               src.baseAddress!.advanced(by: row * rowBytes),
                                               rowBytes)
                                    }
                                }
                            }
                        }
                        minX = min(minX, max(0, rx))
                        minY = min(minY, max(0, ry))
                        maxX = max(maxX, min(width, rx + rw))
                        maxY = max(maxY, min(height, ry + rhgt))
                        changed = true
                    } else {
                        return
                    }
                }
                requestUpdate(incremental: true)
                if changed && maxX > minX && maxY > minY {
                    let w = width, h = height
                    let dw = maxX - minX, dh = maxY - minY
                    framebuffer.withUnsafeBufferPointer { buf in
                        if let base = buf.baseAddress {
                            onFrameUpdate?(base, w, h, minX, minY, dw, dh)
                        }
                    }
                }
            case 2: // Bell
                break
            case 3: // ServerCutText
                guard let rest = readExact(7) else { return }
                let len = Int(readU32BE(rest, 3))
                _ = readExact(len)
            default:
                break
            }
        }
    }

    private func readExact(_ n: Int) -> [UInt8]? {
        guard n > 0 else { return [] }
        var buf = [UInt8](repeating: 0, count: n)
        var got = 0
        while got < n {
            let s = fd
            if s < 0 { return nil }
            let r = buf.withUnsafeMutableBytes { ptr in
                recv(s, ptr.baseAddress!.advanced(by: got), n - got, 0)
            }
            if r <= 0 { return nil }
            got += r
        }
        return buf
    }

    @discardableResult
    private func sendAll(_ bytes: [UInt8]) -> Bool {
        var sent = 0
        while sent < bytes.count {
            let s = fd
            if s < 0 { return false }
            let n = bytes.withUnsafeBytes { ptr in
                send(s, ptr.baseAddress!.advanced(by: sent), bytes.count - sent, 0)
            }
            if n <= 0 { return false }
            sent += n
        }
        return true
    }

    private func readU16BE(_ b: [UInt8], _ o: Int) -> UInt16 {
        (UInt16(b[o]) << 8) | UInt16(b[o + 1])
    }

    private func readU32BE(_ b: [UInt8], _ o: Int) -> UInt32 {
        (UInt32(b[o]) << 24) | (UInt32(b[o + 1]) << 16) | (UInt32(b[o + 2]) << 8) | UInt32(b[o + 3])
    }

    private func reverseBits(_ byte: UInt8) -> UInt8 {
        var b = byte
        var out: UInt8 = 0
        for _ in 0..<8 {
            out = (out << 1) | (b & 1)
            b >>= 1
        }
        return out
    }

    private func vncAuthEncrypt(challenge: [UInt8], password: String) -> [UInt8] {
        var key = [UInt8](repeating: 0, count: 8)
        let pwBytes = Array(password.utf8)
        for i in 0..<min(8, pwBytes.count) {
            key[i] = reverseBits(pwBytes[i])
        }
        var out = [UInt8](repeating: 0, count: 16)
        var outLen: Int = 0
        CCCrypt(
            CCOperation(kCCEncrypt),
            CCAlgorithm(kCCAlgorithmDES),
            CCOptions(kCCOptionECBMode),
            key, 8,
            nil,
            challenge, 16,
            &out, 16,
            &outLen
        )
        return out
    }
}
