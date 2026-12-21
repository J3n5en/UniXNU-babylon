// SPDX-License-Identifier: BSD-2-Clause-Patent
// MIX Fold 3 (babylon) Hardware Monitor View ("硬件总览")

import Charts
import SwiftUI

@available(macOS 26.0, *)
struct OPDHardwareMonitorView: View {
    @ObservedObject var telemetry: OPDTelemetryStore
    @ObservedObject var live: OPDLiveTelemetryFeed

    private var s: OPDCoreTelemetrySample { live.sample }
    private var history: [OPDTelemetryHistoryPoint] { live.history }

    var body: some View {
        ScrollView {
            VStack(spacing: 14) {
                HStack {
                    Text("实时硬件遥测")
                        .font(.subheadline.weight(.semibold))
                        .foregroundStyle(.secondary)
                    Spacer()
                    Picker("时间窗", selection: $telemetry.historyWindow) {
                        ForEach(OPDHistoryWindow.allCases) { w in
                            Text(w.label).tag(w)
                        }
                    }
                    .pickerStyle(.segmented)
                    .labelsHidden()
                    .frame(width: 156)
                }
                row1Gauges
                row2CpuAndBattery
                row3NetworkAndHealth
            }
            .padding(16)
        }
        .onAppear {
            telemetry.refreshSwitchesFromKernel()
        }
    }

    private var row1Gauges: some View {
        let cpuPct = s.cpuTotalUsage * 100.0
        let soc = Double(s.socPct)
        let cols = [GridItem(.adaptive(minimum: 130), spacing: 12)]
        return LazyVGrid(columns: cols, spacing: 12) {
            gaugeCard(
                title: "SM8550 8 核",
                subtitle: String(format: "总负载 %.1f%%", cpuPct),
                value: cpuPct,
                maxValue: 100,
                centerText: String(format: "%.0f%%", cpuPct),
                tint: cpuPct >= 85 ? .red : (cpuPct >= 60 ? .orange : .blue)
            )
            gaugeCard(
                title: "双电芯电池",
                subtitle: s.usbOnline ? (s.dischg ? "已接电源" : "充电中") : "电池供电",
                value: soc,
                maxValue: 100,
                centerText: s.batValid ? "\(s.socPct)%" : "--",
                tint: s.socPct <= 15 ? .red : (s.usbOnline ? .green : .mint)
            )
            gaugeCard(
                title: "折叠双屏",
                subtitle: displaySummary,
                value: Double(s.dpuRefreshHz),
                maxValue: 120,
                centerText: "\(s.dpuRefreshHz)Hz",
                tint: .indigo
            )
            gaugeCard(
                title: "系统健康",
                subtitle: "本次崩溃 \(s.newIpsCount) · 总 \(s.totalIpsCount)",
                value: s.newIpsCount == 0 ? 100 : 40,
                maxValue: 100,
                centerText: s.newIpsCount == 0 ? "OK" : "\(s.newIpsCount)",
                tint: s.newIpsCount == 0 ? .green : .orange
            )
        }
    }

    private var displaySummary: String {
        switch telemetry.displayMode {
        case 1: return "外屏 540×1260@2x"
        case 2: return "内外屏镜像"
        case 3: return "双屏独立扩展"
        default: return "内屏 1080×958@2x"
        }
    }

    private func gaugeCard(title: String, subtitle: String, value: Double, maxValue: Double, centerText: String, tint: Color) -> some View {
        VStack(spacing: 8) {
            Gauge(value: min(max(value, 0), maxValue), in: 0...maxValue) {
                EmptyView()
            } currentValueLabel: {
                Text(centerText)
                    .font(.system(size: 13, weight: .bold, design: .rounded).monospacedDigit())
            }
            .gaugeStyle(.accessoryCircularCapacity)
            .tint(tint)
            .scaleEffect(1.15)
            .frame(height: 54)

            VStack(spacing: 2) {
                Text(title).font(.subheadline.weight(.semibold)).lineLimit(1)
                Text(subtitle).font(.caption2.monospacedDigit()).foregroundStyle(.secondary).lineLimit(1)
            }
        }
        .frame(maxWidth: .infinity)
        .padding(.vertical, 12)
        .padding(.horizontal, 8)
        .opdMonitorCard(cornerRadius: 16)
    }

    private var row2CpuAndBattery: some View {
        let cols = [GridItem(.adaptive(minimum: 260), spacing: 12, alignment: .top)]
        return LazyVGrid(columns: cols, spacing: 12) {
            VStack(alignment: .leading, spacing: 10) {
                HStack {
                    Label("CPU 每核负载与频率", systemImage: "cpu").font(.headline)
                    Spacer()
                    Text(s.cpuPClockMhz > 0
                         ? String(format: "X3 %.2fG · M %.2fG · E %.2fG", Double(s.cpuPClockMhz)/1000.0, Double(s.cpuMClockMhz)/1000.0, Double(s.cpuEClockMhz)/1000.0)
                         : "SM8550 · 8 核")
                        .font(.caption.monospacedDigit())
                        .foregroundStyle(.secondary)
                }
                let cores = s.cpuCoreUsage.map(\.doubleValue)
                let count = max(cores.count, 8)
                HStack(alignment: .bottom, spacing: 6) {
                    ForEach(0..<count, id: \.self) { i in
                        let usage = i < cores.count ? cores[i] : 0
                        VStack(spacing: 4) {
                            GeometryReader { geo in
                                ZStack(alignment: .bottom) {
                                    RoundedRectangle(cornerRadius: 4).fill(Color.primary.opacity(0.08))
                                    RoundedRectangle(cornerRadius: 4)
                                        .fill(i == 7 ? Color.purple : (i >= 3 ? Color.blue : Color.teal))
                                        .frame(height: max(geo.size.height * CGFloat(usage), 3))
                                }
                            }
                            .frame(height: 64)
                            Text("C\(i)").font(.caption2.monospacedDigit()).foregroundStyle(.secondary)
                        }
                    }
                }
            }
            .padding(14)
            .opdMonitorCard(cornerRadius: 16)

            VStack(alignment: .leading, spacing: 10) {
                HStack(spacing: 6) {
                    Label("电源、温控与功耗", systemImage: "thermometer.medium")
                        .font(.headline)
                        .lineLimit(1)
                    Spacer(minLength: 4)
                    let pmLabel = telemetry.powerMode == 1 ? "节能" : (telemetry.powerMode == 2 ? "性能" : "均衡")
                    Text(pmLabel)
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(telemetry.powerMode == 1 ? .green : (telemetry.powerMode == 2 ? .orange : .secondary))
                        .lineLimit(1)
                }

                Picker("", selection: Binding(
                    get: { telemetry.powerMode },
                    set: { telemetry.setPowerMode($0) }
                )) {
                    Label("节能", systemImage: "leaf.fill").tag(1)
                    Label("均衡", systemImage: "gauge.medium").tag(0)
                    Label("性能", systemImage: "flame.fill").tag(2)
                }
                .labelsHidden()
                .pickerStyle(.segmented)
                .controlSize(.small)
                .disabled(telemetry.switchingPowerMode)

                HStack(spacing: 8) {
                    Label("80% 护电池", systemImage: "battery.75percent")
                        .font(.callout)
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                    Spacer(minLength: 4)
                    Toggle("", isOn: Binding(
                        get: { telemetry.chargeLimitOn },
                        set: { telemetry.setChargeLimit(enabled: $0) }
                    ))
                    .labelsHidden()
                    .toggleStyle(.switch)
                    .controlSize(.small)
                }

                HStack(spacing: 8) {
                    Label("屏幕刷新率", systemImage: "sparkles")
                        .font(.callout)
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                    Spacer(minLength: 4)
                    if telemetry.vsyncSupported {
                        Picker("", selection: Binding(
                            get: { telemetry.vsyncHz },
                            set: { telemetry.setVsyncHz($0) }
                        )) {
                            Text("60Hz").tag(60)
                            Text("120Hz").tag(120)
                        }
                        .labelsHidden()
                        .pickerStyle(.segmented)
                        .controlSize(.small)
                        .frame(width: 112)
                        .disabled(telemetry.switchingVsyncHz)
                    } else {
                        Text("\(s.dpuRefreshHz)Hz（待新内核）")
                            .font(.caption.monospacedDigit())
                            .foregroundStyle(.secondary)
                            .lineLimit(1)
                    }
                }

                Divider().opacity(0.25)

                VStack(alignment: .leading, spacing: 6) {
                    if s.thermalValid {
                        infoRow("CPU 峰值 / GPU 温度", String(format: "%.1f °C / %.1f °C（L%d）", s.cpuPeakTempC, s.gpuTempC, s.thermalLevel))
                    }
                    if s.cpuPClockMhz > 0 {
                        infoRow("大核频率（X3 / A715 / A510）", String(format: "%d / %d / %d MHz", s.cpuPClockMhz, s.cpuMClockMhz, s.cpuEClockMhz))
                    }
                    let powerW = abs(Double(s.powerMw)) / 1000.0
                    let bypass = s.usbOnline && telemetry.chargeLimitOn && Int(s.socPct) >= telemetry.chargeLimitPct
                    infoRow("电量与供电", bypass ? "\(s.socPct)% · 旁路降温中" : (s.batValid ? "\(s.socPct)% · \(s.usbOnline ? (s.dischg ? "外接电源" : "USB-PD 充电") : "电池供电")" : "读取中"))
                    if powerW > 0.05 || s.vbatMv > 0 {
                        infoRow("实时功耗 / 电压电流", String(format: "%.1f W（%.2f V / %d mA）", powerW, Double(s.vbatMv) / 1000.0, s.ibatMa))
                    }
                    if s.batTempC > 1 {
                        infoRow("电池温度", String(format: "%.1f °C", s.batTempC))
                    }
                    infoRow("主麦克风源", "AMIC\(telemetry.micSource)")
                }
            }
            .padding(14)
            .opdMonitorCard(cornerRadius: 16)
        }
    }

    private var row3NetworkAndHealth: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack {
                Label("Wi-Fi 7 (en0) 实时吞吐", systemImage: "wifi").font(.headline)
                Spacer()
                Text(String(format: "↓ %.0f KB/s   ↑ %.0f KB/s", s.wifiRxBps / 1024.0, s.wifiTxBps / 1024.0))
                    .font(.caption.monospacedDigit())
                    .foregroundStyle(.secondary)
            }
            OPDDualSparklineView(
                rx: history.suffix(60).map(\.wifiRxKBps),
                tx: history.suffix(60).map(\.wifiTxKBps)
            )
            .frame(height: 54)
        }
        .padding(14)
        .opdMonitorCard(cornerRadius: 16)
    }

    private func infoRow(_ k: String, _ v: String) -> some View {
        HStack(spacing: 6) {
            Text(k).font(.callout).foregroundStyle(.secondary).lineLimit(1)
            Spacer(minLength: 4)
            Text(v).font(.callout.weight(.medium).monospacedDigit()).lineLimit(1).minimumScaleFactor(0.85)
        }
    }
}

/// Lightweight native macOS card chrome for scrolling monitor content.
/// Avoids spawning multiple live CABackdropLayer GPU blur passes inside ScrollView
/// (reserving Liquid Glass for window sidebar & toolbar chrome per macOS 27 HIG).
@available(macOS 26.0, *)
private extension View {
    func opdMonitorCard(cornerRadius: CGFloat) -> some View {
        let shape = RoundedRectangle(cornerRadius: cornerRadius, style: .continuous)
        return self
            .background(Color.primary.opacity(0.055), in: shape)
            .overlay(shape.strokeBorder(Color.primary.opacity(0.09), lineWidth: 0.75))
    }
}
