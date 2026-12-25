import Foundation

/// High-speed Unix domain socket client for the HarmonyOS guest input agent (`hmos.agent0`).
/// Sends 16-byte little-endian packets for 1:1 absolute mouse positioning, clicks, and scrolling.
final class AgentClient {
    static let magic: UInt16 = 0x484D // 'H' 'M'
    static let evtMove: UInt8 = 1
    static let evtButton: UInt8 = 2
    static let evtScroll: UInt8 = 3
    static let evtPing: UInt8 = 4
    static let evtSetCursor: UInt8 = 5
    static let evtQueryCursor: UInt8 = 6

    let socketPath: String
    var onStatusChange: ((Bool) -> Void)?
    var onCursorStyleChange: ((Int) -> Void)?
    var onGuestLocked: (() -> Void)?
    private var lastCursorStyle: Int = -1

    private let queue = DispatchQueue(label: "harmony.agent.client", qos: .userInteractive)
    private var fd: Int32 = -1
    private var running = false
    private let readyLock = NSLock()
    private var ready = false
    var isReady: Bool {
        readyLock.lock()
        defer { readyLock.unlock() }
        return ready
    }
    private var readSource: DispatchSourceRead?
    private var replyBytes = [UInt8]()
    private var pingSent: DispatchTime?
    private var lastPing: DispatchTime?
    private var cursorPending = false

    // Coalesce high-frequency move events (~120Hz) so the guest never lags behind.
    private var pendingMove: (x: Int32, y: Int32)?
    private var moveScheduled = false
    private var reconnectTimer: DispatchSourceTimer?

    init(socketPath: String) {
        self.socketPath = socketPath
    }

    func start() {
        queue.async {
            guard !self.running else { return }
            self.running = true
            self.connectAndLoop()
        }
    }

    func stop() {
        queue.async {
            self.running = false
            self.reconnectTimer?.cancel()
            self.reconnectTimer = nil
            self.closeFD()
            self.setReady(false)
        }
    }

    func sendMove(x: Int32, y: Int32) {
        queue.async { [self] in
            guard self.fd >= 0 else { return }
            self.pendingMove = (x, y)
            if !self.moveScheduled {
                self.moveScheduled = true
                self.queue.asyncAfter(deadline: .now() + .milliseconds(4)) { [weak self] in
                    guard let self = self else { return }
                    self.moveScheduled = false
                    if let m = self.pendingMove {
                        self.pendingMove = nil
                        self.writePacket(type: Self.evtMove, flags: 0, x: m.x, y: m.y, dx: 0, dy: 0)
                    }
                }
            }
        }
    }

    func sendButton(x: Int32, y: Int32, button: Int, down: Bool) {
        queue.async {
            // Flush any pending move before click so button lands at exact cursor location.
            if self.pendingMove != nil {
                self.pendingMove = nil
                self.writePacket(type: Self.evtMove, flags: 0, x: x, y: y, dx: 0, dy: 0)
            }
            let btnBits = UInt8((button & 0x07) << 1)
            let flags = btnBits | (down ? 1 : 0)
            self.writePacket(type: Self.evtButton, flags: flags, x: x, y: y, dx: 0, dy: 0)
        }
    }

    private func notifyLocked() {
        let cb = self.onGuestLocked
        DispatchQueue.main.async { cb?() }
    }

    private func readReplies() {
        guard fd >= 0 else { return }
        var buffer = [UInt8](repeating: 0, count: 4096)
        // Bound each read event so incoming replies cannot monopolize the input queue.
        let n = recv(fd, &buffer, buffer.count, MSG_DONTWAIT)
        if n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            disconnect()
            return
        }
        guard n > 0 else { return }
        replyBytes.append(contentsOf: buffer.prefix(n))
        var offset = 0
        while replyBytes.count - offset >= 4 {
            let reply = replyBytes[offset..<(offset + 4)]
            if reply.elementsEqual([0x4C, 0x4F, 0x43, 0x4B]) {
                notifyLocked()
            } else if reply.elementsEqual([0x50, 0x4F, 0x4E, 0x47]) {
                pingSent = nil
                setReady(true)
            } else if replyBytes[offset] == 0x43 && replyBytes[offset + 1] == 0x53 {
                cursorPending = false
                let style = Int(replyBytes[offset + 2]) | (Int(replyBytes[offset + 3]) << 8)
                if style != lastCursorStyle {
                    lastCursorStyle = style
                    let cb = onCursorStyleChange
                    DispatchQueue.main.async { cb?(style) }
                }
            }
            offset += 4
        }
        replyBytes.removeFirst(offset)
    }

    func sendScroll(x: Int32, y: Int32, dx: Int16, dy: Int16, phase: UInt8 = 0) {
        queue.async {
            self.writePacket(type: Self.evtScroll, flags: phase, x: x, y: y, dx: dx, dy: dy)
        }
    }

    func sendCursorVisible(_ visible: Bool) {
        queue.async {
            self.writePacket(type: Self.evtSetCursor, flags: visible ? 1 : 0, x: 0, y: 0, dx: 0, dy: 0)
        }
    }

    func queryCursorStyle() {
        queue.async {
            guard self.fd >= 0, self.isReady, !self.cursorPending else { return }
            self.cursorPending = self.writePacket(type: Self.evtQueryCursor, flags: 0, x: 0, y: 0, dx: 0, dy: 0)
        }
    }

    private func setReady(_ value: Bool) {
        readyLock.lock()
        let changed = ready != value
        ready = value
        readyLock.unlock()
        if changed {
            let cb = onStatusChange
            DispatchQueue.main.async { cb?(value) }
        }
    }

    private func closeFD() {
        if let source = readSource {
            source.cancel()
            readSource = nil
        } else if fd >= 0 {
            close(fd)
        }
        fd = -1
        pendingMove = nil
        replyBytes.removeAll(keepingCapacity: true)
        pingSent = nil
        lastPing = nil
        cursorPending = false
        lastCursorStyle = -1
    }

    private func disconnect() {
        closeFD()
        setReady(false)
        scheduleReconnect()
    }

    private func connectAndLoop() {
        guard running else { return }
        reconnectTimer?.cancel()
        reconnectTimer = nil
        closeFD()

        let sock = socket(AF_UNIX, SOCK_STREAM, 0)
        guard sock >= 0 else {
            scheduleReconnect()
            return
        }

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let bytes = socketPath.utf8CString
        if bytes.count > MemoryLayout.size(ofValue: addr.sun_path) {
            close(sock)
            scheduleReconnect()
            return
        }
        withUnsafeMutablePointer(to: &addr.sun_path.0) { ptr in
            bytes.withUnsafeBufferPointer { buf in
                if let base = buf.baseAddress {
                    memcpy(ptr, base, buf.count)
                }
            }
        }

        guard fcntl(sock, F_SETFL, O_NONBLOCK) == 0 else {
            close(sock)
            scheduleReconnect()
            return
        }
        let addrLen = socklen_t(MemoryLayout<sockaddr_un>.size)
        let rc = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                connect(sock, $0, addrLen)
            }
        }
        if rc != 0 {
            close(sock)
            setReady(false)
            scheduleReconnect()
            return
        }

        // Prevent SIGPIPE on macOS
        var one: Int32 = 1
        setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))

        self.fd = sock

        let source = DispatchSource.makeReadSource(fileDescriptor: sock, queue: queue)
        source.setEventHandler { [weak self] in
            guard let self = self, self.fd == sock else { return }
            self.readReplies()
        }
        source.setCancelHandler { close(sock) }
        readSource = source
        source.resume()
        sendPing()
        if fd >= 0 { startHealthTimer() }
    }

    private func sendPing() {
        if writePacket(type: Self.evtPing, flags: 0, x: 0, y: 0, dx: 0, dy: 0) {
            let now = DispatchTime.now()
            pingSent = now
            lastPing = now
        }
    }

    private func startHealthTimer() {
        reconnectTimer?.cancel()
        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .now() + .seconds(1), repeating: .seconds(1), leeway: .milliseconds(100))
        timer.setEventHandler { [weak self] in
            guard let self = self, self.running, self.fd >= 0 else { return }
            let now = DispatchTime.now()
            if let sent = self.pingSent {
                if now >= sent + .seconds(10) { self.disconnect() }
            } else if let last = self.lastPing, now >= last + .seconds(5) {
                self.sendPing()
            }
        }
        reconnectTimer = timer
        timer.resume()
    }

    private func scheduleReconnect() {
        guard running else { return }
        reconnectTimer?.cancel()
        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .now() + .milliseconds(800), leeway: .milliseconds(100))
        timer.setEventHandler { [weak self] in
            self?.connectAndLoop()
        }
        timer.resume()
        self.reconnectTimer = timer
    }

    @discardableResult
    private func writePacket(type: UInt8, flags: UInt8, x: Int32, y: Int32, dx: Int16, dy: Int16) -> Bool {
        guard fd >= 0 else { return false }
        var buf = [UInt8](repeating: 0, count: 16)
        buf[0] = UInt8(Self.magic & 0xFF)
        buf[1] = UInt8((Self.magic >> 8) & 0xFF)
        buf[2] = type
        buf[3] = flags
        let ux = UInt32(bitPattern: x)
        let uy = UInt32(bitPattern: y)
        buf[4] = UInt8(ux & 0xFF)
        buf[5] = UInt8((ux >> 8) & 0xFF)
        buf[6] = UInt8((ux >> 16) & 0xFF)
        buf[7] = UInt8((ux >> 24) & 0xFF)
        buf[8] = UInt8(uy & 0xFF)
        buf[9] = UInt8((uy >> 8) & 0xFF)
        buf[10] = UInt8((uy >> 16) & 0xFF)
        buf[11] = UInt8((uy >> 24) & 0xFF)
        let udx = UInt16(bitPattern: dx)
        let udy = UInt16(bitPattern: dy)
        buf[12] = UInt8(udx & 0xFF)
        buf[13] = UInt8((udx >> 8) & 0xFF)
        buf[14] = UInt8(udy & 0xFF)
        buf[15] = UInt8((udy >> 8) & 0xFF)

        var sent = 0
        var retries = 0
        while sent < buf.count {
            let n = buf.withUnsafeBytes { ptr in
                send(fd, ptr.baseAddress!.advanced(by: sent), buf.count - sent, MSG_DONTWAIT)
            }
            if n <= 0 {
                if errno == EINTR { continue }
                if errno == EAGAIN || errno == EWOULDBLOCK {
                    if sent == 0 { return false }
                    if retries < 5 {
                        retries += 1
                        usleep(1000)
                        continue
                    }
                }
                disconnect()
                return false
            }
            sent += n
        }
        return true
    }
}
