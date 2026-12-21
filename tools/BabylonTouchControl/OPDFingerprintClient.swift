// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDFingerprintClient — Native Liquid Glass client for Xiaomi MIX Fold 3 side fingerprint
// (/var/run/org.unixnu.sheng-fingerprint.sock + /var/run/sheng-fp-ui-<uid>.json).
//
// Low-Power Guarantee:
//   ZERO background timers at rest. Progress polling (0.2s) is armed ONLY while an
//   explicit user action (enroll/list/rename/delete/enable/disable) is in flight and
//   is unconditionally invalidated when the request finishes or the store stops.

import Combine
import Darwin
import Foundation

struct OPDFingerprintItem: Identifiable, Equatable {
    let id: String
    let name: String
}

enum OPDFingerprintIPC {
    static let socketPath = "/var/run/org.unixnu.sheng-fingerprint.sock"

    struct IPCError: Error, LocalizedError {
        let message: String
        var errorDescription: String? { message }
    }

    private static func makeAddress() -> sockaddr_un {
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        addr.sun_len = UInt8(MemoryLayout<sockaddr_un>.size)
        let bytes = Array(socketPath.utf8) + [0]
        withUnsafeMutableBytes(of: &addr.sun_path) { raw in
            let count = min(bytes.count, raw.count)
            for i in 0..<count { raw[i] = bytes[i] }
        }
        return addr
    }

    private static func configureSocket(_ fd: Int32, timeoutSec: Int = 300) {
        var tv = timeval(tv_sec: timeoutSec, tv_usec: 0)
        _ = setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        _ = setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        var one: Int32 = 1
        _ = setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
    }

    private static func readLine(_ fd: Int32) throws -> Data {
        var data = Data()
        var byte: UInt8 = 0
        while data.count < 16384 {
            let n = Darwin.read(fd, &byte, 1)
            if n < 0 && errno == EINTR { continue }
            guard n == 1 else { throw IPCError(message: "指纹服务响应中断或超时") }
            if byte == 10 { return data }
            data.append(byte)
        }
        throw IPCError(message: "指纹服务消息过大")
    }

    private static func writeLine(_ fd: Int32, _ data: Data) throws {
        var framed = data
        framed.append(10)
        try framed.withUnsafeBytes { raw in
            var off = 0
            while off < raw.count {
                let n = Darwin.write(fd, raw.baseAddress!.advanced(by: off), raw.count - off)
                if n < 0 && errno == EINTR { continue }
                guard n > 0 else { throw IPCError(message: "无法写入指纹系统服务") }
                off += n
            }
        }
    }

    static func send(_ arguments: [String], timeoutSec: Int = 300) throws -> String {
        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { throw IPCError(message: "无法创建指纹服务连接") }
        defer { Darwin.close(fd) }
        configureSocket(fd, timeoutSec: timeoutSec)

        var addr = makeAddress()
        let rc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.connect(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard rc == 0 else {
            throw IPCError(message: "指纹系统服务未启动（/var/run/org.unixnu.sheng-fingerprint.sock）")
        }

        var peerUid: uid_t = 0
        var peerGid: gid_t = 0
        guard getpeereid(fd, &peerUid, &peerGid) == 0, peerUid == 0 else {
            throw IPCError(message: "不可信的指纹服务对端")
        }

        let payload = try JSONSerialization.data(withJSONObject: arguments)
        try writeLine(fd, payload)

        while true {
            let line = try readLine(fd)
            guard let response = try JSONSerialization.jsonObject(with: line) as? [String: Any] else {
                throw IPCError(message: "无效的指纹服务响应")
            }
            if response["activity"] as? Bool == true { continue }
            if let err = response["error"] as? String {
                let trimmed = err.trimmingCharacters(in: .whitespacesAndNewlines)
                throw IPCError(message: trimmed.isEmpty ? "指纹操作失败" : trimmed)
            }
            guard let result = response["result"] as? String else {
                throw IPCError(message: "无效的指纹服务响应")
            }
            return result
        }
    }
}

@MainActor
final class OPDFingerprintStore: ObservableObject {
    static let maxFingerprints = 5

    @Published var daemonReachable: Bool = false
    @Published var fingerprints: [OPDFingerprintItem] = []
    @Published var sudoEnabled: Bool = false
    @Published var isBusy: Bool = false
    @Published var isEnrolling: Bool = false
    @Published var activeAction: String = ""
    @Published var enrollProgress: Double = 0.0
    @Published var statusText: String = "点击刷新或录入侧边指纹"
    @Published var statusIsError: Bool = false

    private var progressTimer: Timer?
    private var activeRequestId: String = ""

    var hasEnrolledFingerprints: Bool { !fingerprints.isEmpty }

    func stop() {
        stopProgressTimer()
    }

    private func stopProgressTimer() {
        progressTimer?.invalidate()
        progressTimer = nil
    }

    func refresh(onComplete: (() -> Void)? = nil) {
        perform("list", extraArgs: [], timeoutSec: 15, onComplete: onComplete)
    }

    func enroll(onComplete: (() -> Void)? = nil) {
        guard fingerprints.count < Self.maxFingerprints else {
            statusIsError = true
            statusText = "最多录入 \(Self.maxFingerprints) 枚指纹，请先删除一枚"
            return
        }
        perform("enroll", extraArgs: [], timeoutSec: 300, onComplete: onComplete)
    }

    func rename(fid: String, name: String, onComplete: (() -> Void)? = nil) {
        let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty, trimmed.count <= 80 else {
            statusIsError = true
            statusText = "指纹名称需为 1–80 个字符"
            return
        }
        perform("rename", extraArgs: ["--fid", fid, "--name", trimmed], timeoutSec: 15, onComplete: onComplete)
    }

    func delete(fid: String, onComplete: (() -> Void)? = nil) {
        perform("delete", extraArgs: ["--fid", fid], timeoutSec: 15, onComplete: onComplete)
    }

    func setSudoEnabled(_ wantOn: Bool, onComplete: (() -> Void)? = nil) {
        if wantOn && fingerprints.isEmpty && daemonReachable {
            statusIsError = true
            statusText = "请先录入至少一枚侧边指纹，再启用 sudo 指纹验证"
            return
        }
        perform(wantOn ? "enable" : "disable", extraArgs: [], timeoutSec: 15, onComplete: onComplete)
    }

    private func perform(_ action: String, extraArgs: [String], timeoutSec: Int, onComplete: (() -> Void)?) {
        guard !isBusy else { return }
        isBusy = true
        isEnrolling = (action == "enroll")
        activeAction = action
        enrollProgress = 0.0
        statusIsError = false
        statusText = (action == "enroll") ? "请按下并抬起侧边指纹键，逐步变换角度…" : "正在与指纹服务通信…"

        let reqId = UUID().uuidString
        activeRequestId = reqId
        let args = [action, "--request", reqId] + extraArgs
        let prevSudo = sudoEnabled
        let uid = getuid()
        let progressURL = URL(fileURLWithPath: "/var/run/sheng-fp-ui-\(uid).json")

        stopProgressTimer()
        if action == "enroll" {
            progressTimer = Timer.scheduledTimer(withTimeInterval: 0.2, repeats: true) { [weak self] _ in
                Task { @MainActor [weak self] in
                    guard let self, self.isBusy, self.activeRequestId == reqId else { return }
                    guard let data = try? Data(contentsOf: progressURL),
                          let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
                          obj["request"] as? String == reqId else { return }
                    if let t = obj["text"] as? String, !t.isEmpty, self.statusText != t {
                        self.statusText = t
                    }
                    if let p = obj["progress"] as? Double {
                        let clamped = min(max(p, 0.0), 1.0)
                        if abs(self.enrollProgress - clamped) > 0.005 {
                            self.enrollProgress = clamped
                        }
                    }
                }
            }
            progressTimer?.tolerance = 0.05
        }

        DispatchQueue.global(qos: .userInitiated).async {
            var rawResult: String?
            var errMsg: String?
            do {
                rawResult = try OPDFingerprintIPC.send(args, timeoutSec: timeoutSec)
            } catch {
                errMsg = error.localizedDescription
            }
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                self.stopProgressTimer()
                self.isBusy = false
                self.isEnrolling = false
                self.activeAction = ""

                if let result = rawResult,
                   let data = result.data(using: .utf8),
                   let state = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] {
                    self.daemonReachable = true
                    if let arr = state["fingerprints"] as? [[String: String]] {
                        self.fingerprints = arr.compactMap { row in
                            guard let fid = row["id"], !fid.isEmpty else { return nil }
                            return OPDFingerprintItem(id: fid, name: row["name"] ?? "指纹 #\(fid)")
                        }
                    }
                    if let en = state["enabled"] as? Bool {
                        self.sudoEnabled = en
                    }
                    self.enrollProgress = 1.0
                    self.statusIsError = false
                    switch action {
                    case "enroll":
                        self.statusText = "指纹录入成功 · 已录入 \(self.fingerprints.count)/\(Self.maxFingerprints) 枚"
                    case "delete":
                        self.statusText = "已删除指纹 · 剩余 \(self.fingerprints.count)/\(Self.maxFingerprints) 枚"
                    case "rename":
                        self.statusText = "已更新指纹名称"
                    case "enable":
                        self.statusText = "已开启终端 sudo 侧边指纹验证"
                    case "disable":
                        self.statusText = "已关闭终端 sudo 指纹验证"
                    default:
                        self.statusText = "指纹服务就绪 · 已录入 \(self.fingerprints.count)/\(Self.maxFingerprints) 枚"
                    }
                } else {
                    let msg = errMsg ?? "指纹服务未响应"
                    if msg.contains("未启动") || msg.contains("无法创建") {
                        self.daemonReachable = false
                    }
                    if action == "enable" || action == "disable" {
                        self.sudoEnabled = prevSudo
                    }
                    self.statusIsError = true
                    self.statusText = msg
                }
                onComplete?()
            }
        }
    }
}
