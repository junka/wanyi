import CoreBluetooth
import CoreLocation
import Foundation
import HealthKit

/// A run recorded on the phone and streamed to the glasses' run screen
/// (docs/hud-ui.md, "跑步"; platform/link/workout_link.hpp).
///
/// - Distance and pace: Core Location (fitness activity, best accuracy),
///   current pace over the last 30 s of moving.
/// - Heart rate: a Bluetooth heart rate device (chest strap, or a watch
///   broadcasting heart rate; standard service 0x180D, ~1 Hz) when one is
///   connected, else the newest Apple Watch sample from HealthKit (the watch
///   syncs during a workout, often with some delay: the frame says how old).
/// - Every 5 s (and on every state change) a workout frame to the glasses,
///   which run the clock and distance on in between.
/// - At the end the run can be saved to Health as a running workout.
@MainActor
final class WorkoutStore: NSObject, ObservableObject {
    enum Phase { case idle, running, paused }

    // Settings (saved).
    @Published var maxHeartRate: Int { didSet { defaults.set(maxHeartRate, forKey: "runMaxHR"); sendNow() } }
    @Published var backdrop: RunBackdrop {
        didSet { defaults.set(backdrop.rawValue, forKey: "runBackdrop"); sendNow() }
    }
    @Published var saveToHealth: Bool { didSet { defaults.set(saveToHealth, forKey: "runSaveHealth") } }
    /// Run or ride: a ride shows speed (km/h) on the glasses instead of pace.
    @Published var sport: WorkoutSport {
        didSet { defaults.set(sport.rawValue, forKey: "runSport"); sendNow() }
    }

    // The run.
    @Published private(set) var phase: Phase = .idle
    @Published private(set) var seconds = 0
    @Published private(set) var meters = 0.0
    @Published private(set) var pace = 0          // s/km
    @Published private(set) var averagePace = 0
    @Published private(set) var heartRate = 0
    @Published private(set) var heartRateDate: Date?
    @Published private(set) var heartRateSource = "无"
    @Published private(set) var lastNote = ""

    // Heart rate devices.
    @Published private(set) var strapName: String?
    @Published private(set) var strapState = "未连接"
    @Published private(set) var found: [CBPeripheral] = []
    @Published private(set) var scanning = false
    @Published private(set) var healthAuthorized = false

    /// Sends a frame to the glasses; false when not connected.
    var send: ((WorkoutFrame) -> Bool)?

    private let defaults = UserDefaults.standard
    private let health = HKHealthStore()
    private let location = CLLocationManager()
    private var central: CBCentralManager?
    private var strap: CBPeripheral?
    private var wantStrap: UUID?

    private var startDate = Date()
    private var movingSeconds = 0.0
    private var lastTick: Date?
    private var lastFix: CLLocation?
    private var trail: [(t: Double, m: Double)] = []  // (moving seconds, meters)
    private var timer: Timer?
    private var nextSend = Date.distantPast
    private var strapReadings: [(Date, Int)] = []
    private var lastStrapSample = Date.distantPast
    private var hrQuery: HKAnchoredObjectQuery?
    private var builder: HKWorkoutBuilder?
    private var pausedAt: Date?

    override init() {
        let saved = UserDefaults.standard
        maxHeartRate = saved.object(forKey: "runMaxHR") as? Int ?? 190
        backdrop = RunBackdrop(rawValue: saved.integer(forKey: "runBackdrop")) ?? .map
        if saved.object(forKey: "runBackdrop") == nil { backdrop = .map }
        saveToHealth = saved.object(forKey: "runSaveHealth") as? Bool ?? true
        sport = WorkoutSport(rawValue: saved.integer(forKey: "runSport")) ?? .run
        if let id = saved.string(forKey: "runStrap") { wantStrap = UUID(uuidString: id) }
        strapName = saved.string(forKey: "runStrapName")
        super.init()
        location.delegate = self
        location.activityType = .fitness
        location.desiredAccuracy = kCLLocationAccuracyBest
        location.distanceFilter = 3
        location.pausesLocationUpdatesAutomatically = false
        if wantStrap != nil { startCentral() }  // reconnect the remembered strap
    }

    var healthAvailable: Bool { HKHealthStore.isHealthDataAvailable() }

    // MARK: - Commands (from the screen, or said to the glasses)

    /// "start", "pause", "resume", "end" (soc_action "workout" from the glasses).
    func handle(command: String) {
        switch command {
        case "start": start()
        case "pause": pause()
        case "resume": resume()
        case "end": end()
        default: break
        }
    }

    func start() {
        guard phase == .idle else { return }
        phase = .running
        startDate = Date()
        movingSeconds = 0
        lastTick = startDate
        lastFix = nil
        trail = [(0, 0)]
        meters = 0
        seconds = 0
        pace = 0
        averagePace = 0
        strapReadings = []
        lastNote = ""
        if location.authorizationStatus == .notDetermined { location.requestWhenInUseAuthorization() }
        // Keep recording with the screen off (the blue location indicator shows).
        location.allowsBackgroundLocationUpdates = true
        location.showsBackgroundLocationIndicator = true
        location.startUpdatingLocation()
        startHeartRateQuery()
        if saveToHealth && healthAuthorized {
            let config = HKWorkoutConfiguration()
            config.activityType = .running
            config.locationType = .outdoor
            let b = HKWorkoutBuilder(healthStore: health, configuration: config, device: .local())
            b.beginCollection(withStart: startDate) { _, _ in }
            builder = b
        }
        let t = Timer(timeInterval: 1, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated { self?.tick() }
        }
        RunLoop.main.add(t, forMode: .common)  // keeps ticking while a list scrolls
        timer = t
        sendNow(.start)
    }

    func pause() {
        guard phase == .running else { return }
        tick()
        phase = .paused
        pausedAt = Date()
        lastFix = nil  // no distance across the pause
        sendNow()
    }

    func resume() {
        guard phase == .paused else { return }
        if let from = pausedAt {
            builder?.addWorkoutEvents([HKWorkoutEvent(type: .pause, dateInterval: DateInterval(start: from, end: Date()),
                                                      metadata: nil)]) { _, _ in }
        }
        pausedAt = nil
        phase = .running
        lastTick = Date()
        sendNow()
    }

    func end() {
        guard phase != .idle else { return }
        tick()
        timer?.invalidate()
        timer = nil
        location.stopUpdatingLocation()
        location.allowsBackgroundLocationUpdates = false
        if let q = hrQuery { health.stop(q) }
        hrQuery = nil
        sendNow(.end)
        phase = .idle
        finishHealthWorkout()
    }

    // MARK: - Every second

    private func tick() {
        let now = Date()
        if phase == .running, let last = lastTick { movingSeconds += now.timeIntervalSince(last) }
        lastTick = now
        seconds = Int(movingSeconds)
        // Current pace over the last 30 s of moving; average over the run.
        if let first = trail.first, let lastPoint = trail.last, lastPoint.m - first.m > 5, lastPoint.t - first.t > 5,
           movingSeconds - lastPoint.t < 15 {
            pace = Int(((lastPoint.t - first.t) / (lastPoint.m - first.m) * 1000).rounded())
        } else if phase == .running && movingSeconds > 20 {
            pace = 0  // standing: no fresh distance
        }
        averagePace = meters > 10 ? Int((movingSeconds / meters * 1000).rounded()) : 0
        if strap?.state == .connected && now.timeIntervalSince(lastStrapSample) > 15 &&
            heartRateSource == (strapName ?? "心率带") {
            heartRateSource = "心率带（无信号）"  // off the chest; the glasses see the sample age
        }
        if now >= nextSend { sendNow() }
    }

    private func sendNow(_ state: WorkoutState? = nil) {
        guard phase != .idle || state == .end else { return }
        let frame = WorkoutFrame()
        frame.state = state ?? (phase == .paused ? .pause : .run)
        frame.seconds = Int(movingSeconds)
        frame.meters = meters
        frame.paceSeconds = phase == .running ? pace : 0
        frame.averagePaceSeconds = averagePace
        frame.heartRate = heartRate
        frame.heartRateAge = heartRateDate.map { max(0, Int(Date().timeIntervalSince($0))) } ?? 0
        frame.maxHeartRate = maxHeartRate
        frame.backdrop = backdrop
        frame.sport = sport
        _ = send?(frame)
        nextSend = Date().addingTimeInterval(5)
    }

    // MARK: - Health

    func requestHealth() {
        guard healthAvailable, let hr = HKObjectType.quantityType(forIdentifier: .heartRate),
              let distance = HKObjectType.quantityType(forIdentifier: .distanceWalkingRunning) else { return }
        let share: Set<HKSampleType> = [HKObjectType.workoutType(), distance, hr]
        health.requestAuthorization(toShare: share, read: [hr]) { [weak self] ok, error in
            DispatchQueue.main.async {
                guard let self else { return }
                self.healthAuthorized = ok
                if let error { self.lastNote = "健康授权失败：\(error.localizedDescription)" }
            }
        }
    }

    func refreshHealthStatus() {
        guard healthAvailable else { return }
        // Read permission is never revealed; the share status says whether the user was asked.
        healthAuthorized = health.authorizationStatus(for: HKObjectType.workoutType()) == .sharingAuthorized
    }

    private func startHeartRateQuery() {
        guard healthAvailable, let type = HKObjectType.quantityType(forIdentifier: .heartRate) else { return }
        let since = HKQuery.predicateForSamples(withStart: Date().addingTimeInterval(-120), end: nil)
        let handler: (HKAnchoredObjectQuery, [HKSample]?, [HKDeletedObject]?, HKQueryAnchor?, Error?) -> Void = {
            [weak self] _, samples, _, _, _ in
            guard let newest = (samples as? [HKQuantitySample])?.max(by: { $0.endDate < $1.endDate }) else { return }
            let bpm = Int(newest.quantity.doubleValue(for: HKUnit.count().unitDivided(by: .minute())).rounded())
            let date = newest.endDate
            DispatchQueue.main.async { self?.watchHeartRate(bpm, at: date) }
        }
        let q = HKAnchoredObjectQuery(type: type, predicate: since, anchor: nil, limit: HKObjectQueryNoLimit,
                                      resultsHandler: handler)
        q.updateHandler = handler
        health.execute(q)
        hrQuery = q
    }

    private func watchHeartRate(_ bpm: Int, at date: Date) {
        // A connected strap wins while it is sending.
        if strap?.state == .connected && Date().timeIntervalSince(lastStrapSample) < 15 { return }
        if let current = heartRateDate, current > date { return }
        heartRate = bpm
        heartRateDate = date
        heartRateSource = "Apple Watch（健康）"
    }

    private func finishHealthWorkout() {
        guard let b = builder else { return }
        builder = nil
        let end = Date()
        var samples: [HKSample] = []
        if meters > 0, let type = HKQuantityType.quantityType(forIdentifier: .distanceWalkingRunning) {
            samples.append(HKQuantitySample(type: type, quantity: HKQuantity(unit: .meter(), doubleValue: meters),
                                            start: startDate, end: end))
        }
        // Strap readings, one every 5 s (Apple Watch samples are in Health already).
        if let type = HKQuantityType.quantityType(forIdentifier: .heartRate) {
            let unit = HKUnit.count().unitDivided(by: .minute())
            var last = Date.distantPast
            for (date, bpm) in strapReadings where date.timeIntervalSince(last) >= 5 {
                samples.append(HKQuantitySample(type: type, quantity: HKQuantity(unit: unit, doubleValue: Double(bpm)),
                                                start: date, end: date))
                last = date
            }
        }
        let meters = self.meters
        let finish = { [weak self] in
            b.endCollection(withEnd: end) { _, _ in
                b.finishWorkout { workout, error in
                    DispatchQueue.main.async {
                        self?.lastNote = workout != nil
                            ? String(format: "已保存到“健康”：%.2f 公里", meters / 1000)
                            : "保存到“健康”失败：\(error?.localizedDescription ?? "")"
                    }
                }
            }
        }
        if samples.isEmpty { finish() } else { b.add(samples) { _, _ in finish() } }
    }

    // MARK: - Bluetooth heart rate (service 0x180D, measurement 0x2A37)

    private static let hrService = CBUUID(string: "180D")
    private static let hrMeasurement = CBUUID(string: "2A37")

    func scan() {
        startCentral()
        guard let central, central.state == .poweredOn else { return }
        found = central.retrieveConnectedPeripherals(withServices: [Self.hrService])  // watches already paired
        scanning = true
        central.scanForPeripherals(withServices: [Self.hrService])
        DispatchQueue.main.asyncAfter(deadline: .now() + 15) { [weak self] in self?.stopScan() }
    }

    func stopScan() {
        central?.stopScan()
        scanning = false
    }

    func connect(_ p: CBPeripheral) {
        stopScan()
        if let old = strap, old != p { central?.cancelPeripheralConnection(old) }
        strap = p
        p.delegate = self
        strapState = "连接中"
        central?.connect(p)
        wantStrap = p.identifier
        defaults.set(p.identifier.uuidString, forKey: "runStrap")
        defaults.set(p.name ?? "心率设备", forKey: "runStrapName")
        strapName = p.name ?? "心率设备"
    }

    func forgetStrap() {
        if let p = strap { central?.cancelPeripheralConnection(p) }
        strap = nil
        wantStrap = nil
        strapName = nil
        strapState = "未连接"
        defaults.removeObject(forKey: "runStrap")
        defaults.removeObject(forKey: "runStrapName")
    }

    private func startCentral() {
        if central == nil { central = CBCentralManager(delegate: self, queue: nil) }
    }

    private func strapHeartRate(_ data: Data) {
        // Flags bit 0: the value is UInt16, else UInt8 (Heart Rate Measurement).
        guard let flags = data.first else { return }
        let bpm: Int
        if flags & 0x01 != 0 {
            guard data.count >= 3 else { return }
            bpm = Int(data[data.startIndex + 1]) | Int(data[data.startIndex + 2]) << 8
        } else {
            guard data.count >= 2 else { return }
            bpm = Int(data[data.startIndex + 1])
        }
        guard bpm > 0 else { return }  // no skin contact
        let now = Date()
        heartRate = bpm
        heartRateDate = now
        lastStrapSample = now
        heartRateSource = strapName ?? "心率带"
        if phase != .idle { strapReadings.append((now, bpm)) }
    }
}

// MARK: - Location

extension WorkoutStore: CLLocationManagerDelegate {
    nonisolated func locationManager(_ manager: CLLocationManager, didUpdateLocations locations: [CLLocation]) {
        MainActor.assumeIsolated {
            for fix in locations { add(fix) }
        }
    }

    private func add(_ fix: CLLocation) {
        guard phase == .running, fix.horizontalAccuracy >= 0, fix.horizontalAccuracy <= 25,
              abs(fix.timestamp.timeIntervalSinceNow) < 10 else { return }
        if let last = lastFix {
            let step = fix.distance(from: last)
            // Ignore jitter while standing and jumps faster than a sprint.
            let dt = fix.timestamp.timeIntervalSince(last.timestamp)
            if step < 2 || dt <= 0 || step / dt > 12 { return }
            meters += step
            let t = movingSeconds + (lastTick.map { Date().timeIntervalSince($0) } ?? 0)
            trail.append((t, meters))
            while trail.count > 2, let first = trail.first, t - first.t > 30 { trail.removeFirst() }
        }
        lastFix = fix
    }
}

// MARK: - Bluetooth

extension WorkoutStore: CBCentralManagerDelegate, CBPeripheralDelegate {
    nonisolated func centralManagerDidUpdateState(_ central: CBCentralManager) {
        MainActor.assumeIsolated {
            guard central.state == .poweredOn else {
                strapState = central.state == .unauthorized ? "未允许蓝牙" : "蓝牙未打开"
                return
            }
            // The remembered strap, if the system knows it.
            if strap == nil, let id = wantStrap, let p = central.retrievePeripherals(withIdentifiers: [id]).first {
                connect(p)
            }
        }
    }

    nonisolated func centralManager(_ central: CBCentralManager, didDiscover peripheral: CBPeripheral,
                                    advertisementData: [String: Any], rssi RSSI: NSNumber) {
        MainActor.assumeIsolated {
            if !found.contains(where: { $0.identifier == peripheral.identifier }) { found.append(peripheral) }
        }
    }

    nonisolated func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        MainActor.assumeIsolated {
            strapState = "已连接"
            peripheral.discoverServices([Self.hrService])
        }
    }

    nonisolated func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral,
                                    error: Error?) {
        MainActor.assumeIsolated {
            guard peripheral == strap else { return }
            strapState = "已断开，正在重连"
            central.connect(peripheral)  // pending until it is back in range
        }
    }

    nonisolated func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral,
                                    error: Error?) {
        MainActor.assumeIsolated { strapState = "连接失败" }
    }

    nonisolated func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        MainActor.assumeIsolated {
            for s in peripheral.services ?? [] where s.uuid == Self.hrService {
                peripheral.discoverCharacteristics([Self.hrMeasurement], for: s)
            }
        }
    }

    nonisolated func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService,
                                error: Error?) {
        MainActor.assumeIsolated {
            for c in service.characteristics ?? [] where c.uuid == Self.hrMeasurement {
                peripheral.setNotifyValue(true, for: c)
            }
        }
    }

    nonisolated func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic,
                                error: Error?) {
        MainActor.assumeIsolated {
            if let data = characteristic.value { strapHeartRate(data) }
        }
    }
}

extension WorkoutSport {
    var label: String {
        switch self {
        case .run: return "跑步"
        case .ride: return "骑行"
        @unknown default: return "跑步"
        }
    }
}

extension RunBackdrop {
    var label: String {
        switch self {
        case .data: return "只看数据"
        case .nav: return "转向提示"
        case .map: return "地图（调暗）"
        @unknown default: return "地图（调暗）"
        }
    }
}

/// 5'12" for 312 s/km.
func paceText(_ seconds: Int) -> String {
    guard seconds > 0, seconds < 1800 else { return "--'--\"" }
    return String(format: "%d'%02d\"", seconds / 60, seconds % 60)
}

/// 11.5 (km/h) for 312 s/km.
func speedText(_ seconds: Int) -> String {
    guard seconds > 0, seconds < 1800 else { return "--" }
    return String(format: "%.1f", 3600.0 / Double(seconds))
}

func clockText(_ seconds: Int) -> String {
    seconds >= 3600 ? String(format: "%d:%02d:%02d", seconds / 3600, seconds / 60 % 60, seconds % 60)
        : String(format: "%d:%02d", seconds / 60, seconds % 60)
}
