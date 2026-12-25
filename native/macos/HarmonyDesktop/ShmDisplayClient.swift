import Foundation
import Darwin

/// Zero-copy shared-memory framebuffer reader (`instances/pc/fb.shm`) published by
/// libvirglrenderer (`HMOS7_FB_SHM`) when running Apple M5 Metal (Venus).
final class ShmDisplayClient {
    static let magic: UInt32 = 0x484D4642 // "HMFB"
    static let headerSize = 64

    let path: String
    var onConnect: ((Int, Int) -> Void)?
    var onDisconnect: ((String) -> Void)?
    /// (pixelPtr, width, height, isRGBA)
    var onFrameUpdate: ((UnsafePointer<UInt8>, Int, Int, Bool) -> Void)?

    private let queue = DispatchQueue(label: "harmony.shm.display", qos: .userInitiated)
    private var timer: DispatchSourceTimer?
    private var mappedPtr: UnsafeMutableRawPointer?
    private var mappedSize: Int = 0
    private var nextMapAttempt = DispatchTime.now()
    private var lastSeq: UInt64 = 0
    private var lastW: Int = 0
    private var lastH: Int = 0
    private var connected = false
    private var running = false

    init(path: String) {
        self.path = path
    }

    func start() {
        queue.async {
            guard !self.running else { return }
            self.running = true
            self.nextMapAttempt = .now()
            self.scheduleTimer()
        }
    }

    func stop() {
        queue.async {
            self.running = false
            self.timer?.cancel()
            self.timer = nil
            self.unmap()
            self.connected = false
        }
    }

    private func scheduleTimer() {
        timer?.cancel()
        let t = DispatchSource.makeTimerSource(queue: queue)
        t.schedule(deadline: .now(), repeating: .nanoseconds(16_666_667), leeway: .milliseconds(2))
        t.setEventHandler { [weak self] in
            self?.tick()
        }
        timer = t
        t.resume()
    }

    private func unmap() {
        if let p = mappedPtr {
            munmap(p, mappedSize)
            mappedPtr = nil
            mappedSize = 0
        }
    }

    private func tryOpenAndMap() -> Bool {
        let fd = open(path, O_RDONLY)
        guard fd >= 0 else { return false }
        defer { close(fd) }
        var st = stat()
        guard fstat(fd, &st) == 0, st.st_size >= Self.headerSize else { return false }
        let sz = Int(st.st_size)
        guard let p = mmap(nil, sz, PROT_READ, MAP_SHARED, fd, 0), p != MAP_FAILED else {
            return false
        }
        mappedPtr = p
        mappedSize = sz
        lastSeq = 0
        return true
    }

    private func tick() {
        guard running else { return }
        if mappedPtr == nil {
            guard DispatchTime.now() >= nextMapAttempt else { return }
            if !tryOpenAndMap() {
                nextMapAttempt = .now() + .milliseconds(500)
                return
            }
        }
        guard let base = mappedPtr else { return }

        let seqPtr = base.advanced(by: 32).assumingMemoryBound(to: UInt64.self)
        let seq1 = seqPtr.pointee
        OSMemoryBarrier()
        // Odd seq means writer is mid-copy (seqlock); wait for next tick.
        if (seq1 & 1) != 0 || (seq1 == lastSeq && connected) {
            return
        }

        guard base.load(fromByteOffset: 0, as: UInt32.self) == Self.magic else { return }

        let w = Int(base.load(fromByteOffset: 8, as: UInt32.self))
        let h = Int(base.load(fromByteOffset: 12, as: UInt32.self))
        let fmt = base.load(fromByteOffset: 20, as: UInt32.self)
        guard w > 0, h > 0, w <= (mappedSize - Self.headerSize) / 4 / h else { return }

        let isRGBA = (fmt == 1)
        if !connected || w != lastW || h != lastH {
            connected = true
            lastW = w
            lastH = h
            let cb = onConnect
            DispatchQueue.main.async { cb?(w, h) }
        }
        let pixels = base.advanced(by: Self.headerSize).assumingMemoryBound(to: UInt8.self)
        autoreleasepool { onFrameUpdate?(pixels, w, h, isRGBA) }
        OSMemoryBarrier()
        let seq2 = seqPtr.pointee
        if seq2 == seq1 {
            lastSeq = seq1
        }
    }
}

/// Lightweight QMP Unix-socket keyboard client for `virtio-gpu-gl-pci` Venus mode
/// (replaces RFB keyboard forwarding when VNC is disabled).
final class QmpInputClient {
    let socketPath: String
    private let queue = DispatchQueue(label: "harmony.qmp.input", qos: .userInteractive)
    private var fd: Int32 = -1
    private var running = false
    private var reconnectTimer: DispatchSourceTimer?

    init(socketPath: String) {
        self.socketPath = socketPath
    }

    func start() {
        queue.async {
            guard !self.running else { return }
            self.running = true
            self.connect()
        }
    }

    func stop() {
        queue.async {
            self.running = false
            self.reconnectTimer?.cancel()
            self.reconnectTimer = nil
            self.closeFD()
        }
    }

    func sendKey(down: Bool, xtKeycode: UInt32) {
        queue.async {
            guard self.fd >= 0 else { return }
            let json = "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"key\",\"data\":{\"down\":\(down ? "true" : "false"),\"key\":{\"type\":\"number\",\"data\":\(xtKeycode)}}}]}}\n"
            self.writeAll(json)
        }
    }

    func wakeGuest() {
        queue.async { [self] in
            guard self.fd >= 0 else { return }
            self.writeAll("{\"execute\":\"send-key\",\"arguments\":{\"keys\":[{\"type\":\"qcode\",\"data\":\"shift\"}]}}\n")
            self.queue.asyncAfter(deadline: .now() + .milliseconds(400)) { [weak self] in
                guard let self = self, self.fd >= 0 else { return }
                self.writeAll("{\"execute\":\"send-key\",\"arguments\":{\"keys\":[{\"type\":\"qcode\",\"data\":\"ret\"}]}}\n")
            }
        }
    }

    private func closeFD() {
        if fd >= 0 {
            close(fd)
            fd = -1
        }
    }

    private func connect() {
        guard running else { return }
        closeFD()
        let sock = socket(AF_UNIX, SOCK_STREAM, 0)
        guard sock >= 0 else { scheduleReconnect(); return }
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let bytes = socketPath.utf8CString
        guard bytes.count <= MemoryLayout.size(ofValue: addr.sun_path) else {
            close(sock); scheduleReconnect(); return
        }
        withUnsafeMutablePointer(to: &addr.sun_path.0) { ptr in
            bytes.withUnsafeBufferPointer { buf in
                if let base = buf.baseAddress { memcpy(ptr, base, buf.count) }
            }
        }
        let rc = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.connect(sock, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard rc == 0 else {
            close(sock)
            scheduleReconnect()
            return
        }
        fd = sock
        var buf = [UInt8](repeating: 0, count: 4096)
        _ = recv(fd, &buf, buf.count, 0) // greeting
        writeAll("{\"execute\":\"qmp_capabilities\"}\n")
        _ = recv(fd, &buf, buf.count, 0) // capabilities ack
        drainLoop(sock: sock)
    }

    private func drainLoop(sock: Int32) {
        DispatchQueue.global(qos: .utility).async { [weak self] in
            var buf = [UInt8](repeating: 0, count: 4096)
            while true {
                let n = recv(sock, &buf, buf.count, 0)
                if n <= 0 { break }
            }
            guard let client = self else { return }
            client.queue.async { [weak client] in
                guard let self = client, self.fd == sock else { return }
                self.closeFD()
                self.scheduleReconnect()
            }
        }
    }

    private func writeAll(_ str: String) {
        guard fd >= 0 else { return }
        let data = Array(str.utf8)
        data.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return }
            var sent = 0
            while sent < raw.count {
                let n = send(fd, base.advanced(by: sent), raw.count - sent, MSG_NOSIGNAL)
                if n <= 0 {
                    closeFD()
                    scheduleReconnect()
                    return
                }
                sent += n
            }
        }
    }

    private func scheduleReconnect() {
        guard running else { return }
        reconnectTimer?.cancel()
        let t = DispatchSource.makeTimerSource(queue: queue)
        t.schedule(deadline: .now() + .milliseconds(500))
        t.setEventHandler { [weak self] in
            self?.reconnectTimer?.cancel()
            self?.reconnectTimer = nil
            self?.connect()
        }
        reconnectTimer = t
        t.resume()
    }
}
