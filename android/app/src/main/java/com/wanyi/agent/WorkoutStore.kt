package com.wanyi.agent

import android.Manifest
import android.annotation.SuppressLint
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.pm.ServiceInfo
import android.location.Location
import android.location.LocationListener
import android.location.LocationManager
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.ParcelUuid
import android.os.SystemClock
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableDoubleStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.core.content.ContextCompat
import java.util.UUID
import kotlin.math.abs
import kotlin.math.roundToInt

/** Running or riding: the glasses show pace for a run, speed for a ride. */
enum class Sport(val code: Int, val label: String) { RUN(0, "跑步"), RIDE(1, "骑行") }

/** What the glasses' run screen shows behind the numbers (RunBackdrop). */
enum class RunBackdrop(val code: Int, val label: String) {
    MAP(2, "地图（调暗）"), NAV(1, "转向提示"), DATA(0, "只看数据")
}

/**
 * A run recorded on the phone and streamed to the glasses' run screen, the
 * Android counterpart of ios/App/Workout.swift's WorkoutStore:
 *
 * - Distance and pace from GPS; current pace over the last 30 s of moving.
 * - Heart rate from a Bluetooth heart rate device (service 0x180D, ~1 Hz):
 *   a chest strap or a watch broadcasting heart rate. (iOS also reads Apple
 *   Watch samples from Health; there is no Android counterpart here.)
 * - Every 5 s, and on every state change, a workout frame to the glasses,
 *   which run the clock and distance on in between.
 * - [WorkoutService] keeps the run going with the screen off.
 *
 * Main thread only; Bluetooth and location callbacks are posted to it.
 */
@SuppressLint("MissingPermission")  // every entry point checks the runtime permission first
class WorkoutStore(private val context: Context, private val session: AgentSession) {
    enum class Phase { IDLE, RUNNING, PAUSED }

    private val prefs = context.getSharedPreferences("wanyi_run", Context.MODE_PRIVATE)
    private val handler = Handler(Looper.getMainLooper())

    // Settings (saved).
    var maxHeartRate by mutableIntStateOf(prefs.getInt("maxHR", 190))
        private set
    var backdrop by mutableStateOf(RunBackdrop.entries.firstOrNull { it.code == prefs.getInt("backdrop", 2) }
        ?: RunBackdrop.MAP)
        private set

    var sport by mutableStateOf(Sport.entries.firstOrNull { it.code == prefs.getInt("sport", 0) } ?: Sport.RUN)
        private set

    // The run.
    var phase by mutableStateOf(Phase.IDLE)
        private set
    var seconds by mutableIntStateOf(0)
        private set
    var meters by mutableDoubleStateOf(0.0)
        private set
    var pace by mutableIntStateOf(0)           // s/km
        private set
    var averagePace by mutableIntStateOf(0)
        private set
    var heartRate by mutableIntStateOf(0)
        private set
    var heartRateSource by mutableStateOf("无")
        private set
    var lastNote by mutableStateOf("")
        private set

    // Heart rate devices.
    var strapName by mutableStateOf(prefs.getString("strapName", null))
        private set
    var strapState by mutableStateOf("未连接")
        private set
    var found by mutableStateOf<List<Pair<String, String>>>(emptyList())  // address, name
        private set
    var scanning by mutableStateOf(false)
        private set

    private var movingSeconds = 0.0
    private var lastTick = 0L
    private var lastFix: Location? = null
    private val trail = ArrayDeque<Pair<Double, Double>>()  // (moving seconds, meters)
    private var nextSend = 0L
    private var heartRateAt = 0L
    private var lastStrapSample = 0L
    private var gatt: BluetoothGatt? = null
    private var strapAddress: String? = prefs.getString("strapAddress", null)

    private val locationManager = context.getSystemService(LocationManager::class.java)
    private val bluetooth = context.getSystemService(BluetoothManager::class.java)?.adapter

    init {
        // Reconnect the remembered strap.
        strapAddress?.let { if (hasBluetoothPermission()) connect(it, strapName ?: "心率设备") }
    }

    fun changeMaxHeartRate(value: Int) {
        maxHeartRate = value.coerceIn(120, 220)
        prefs.edit().putInt("maxHR", maxHeartRate).apply()
        sendNow()
    }

    /** Run or ride; fixed while a workout is on. */
    fun changeSport(value: Sport) {
        if (phase != Phase.IDLE) return
        sport = value
        prefs.edit().putInt("sport", value.code).apply()
    }

    fun changeBackdrop(value: RunBackdrop) {
        backdrop = value
        prefs.edit().putInt("backdrop", value.code).apply()
        sendNow()
    }

    // --- Commands (from the screen, or said to the glasses) ---

    /** "start", "pause", "resume", "end" (soc_action "workout" from the glasses). */
    fun handle(command: String) {
        when (command) {
            "start" -> start()
            "pause" -> pause()
            "resume" -> resume()
            "end" -> end()
        }
    }

    fun start() {
        if (phase != Phase.IDLE) return
        if (!hasLocationPermission()) {
            lastNote = "需要定位权限才能记录距离和配速"
            return
        }
        phase = Phase.RUNNING
        movingSeconds = 0.0
        lastTick = SystemClock.elapsedRealtime()
        lastFix = null
        trail.clear()
        trail.addLast(0.0 to 0.0)
        meters = 0.0
        seconds = 0
        pace = 0
        averagePace = 0
        lastNote = ""
        locationManager?.requestLocationUpdates(LocationManager.GPS_PROVIDER, 1000L, 3f, locationListener,
            Looper.getMainLooper())
        WorkoutService.start(context)
        handler.post(ticker)
        sendNow(STATE_START)
    }

    fun pause() {
        if (phase != Phase.RUNNING) return
        tick()
        phase = Phase.PAUSED
        lastFix = null  // no distance across the pause
        sendNow()
    }

    fun resume() {
        if (phase != Phase.PAUSED) return
        phase = Phase.RUNNING
        lastTick = SystemClock.elapsedRealtime()
        sendNow()
    }

    fun end() {
        if (phase == Phase.IDLE) return
        tick()
        handler.removeCallbacks(ticker)
        locationManager?.removeUpdates(locationListener)
        sendNow(STATE_END)
        phase = Phase.IDLE
        lastNote = "${sport.label} %.2f 公里，用时 %s".format(meters / 1000, clockText(seconds))
        WorkoutService.stop(context)
    }

    fun release() {
        end()
        stopScan()
        gatt?.close()
        gatt = null
    }

    // --- Every second ---

    private val ticker = object : Runnable {
        override fun run() {
            if (phase == Phase.IDLE) return
            tick()
            handler.postDelayed(this, 1000)
        }
    }

    private fun tick() {
        val now = SystemClock.elapsedRealtime()
        if (phase == Phase.RUNNING) movingSeconds += (now - lastTick) / 1000.0
        lastTick = now
        seconds = movingSeconds.toInt()
        // Current pace over the last 30 s of moving; average over the run.
        val first = trail.firstOrNull()
        val last = trail.lastOrNull()
        if (first != null && last != null && last.second - first.second > 5 && last.first - first.first > 5 &&
            movingSeconds - last.first < 15) {
            pace = ((last.first - first.first) / (last.second - first.second) * 1000).roundToInt()
        } else if (phase == Phase.RUNNING && movingSeconds > 20) {
            pace = 0  // standing: no fresh distance
        }
        averagePace = if (meters > 10) (movingSeconds / meters * 1000).roundToInt() else 0
        if (gatt != null && now - lastStrapSample > 15_000 && heartRateSource == (strapName ?: "心率带")) {
            heartRateSource = "心率带（无信号）"  // off the chest; the glasses see the sample age
        }
        if (now >= nextSend) sendNow()
    }

    private fun sendNow(state: Int? = null) {
        if (phase == Phase.IDLE && state != STATE_END) return
        val frameState = state ?: if (phase == Phase.PAUSED) STATE_PAUSE else STATE_RUN
        val age = if (heartRateAt > 0) ((SystemClock.elapsedRealtime() - heartRateAt) / 1000).toInt() else 0
        session.sendWorkout(frameState, movingSeconds.toInt(), meters,
            if (phase == Phase.RUNNING) pace else 0, averagePace, heartRate, age, maxHeartRate, backdrop.code,
            sport.code)
        nextSend = SystemClock.elapsedRealtime() + 5000
    }

    // --- Location ---

    private val locationListener = LocationListener { fix -> add(fix) }

    private fun add(fix: Location) {
        if (phase != Phase.RUNNING || !fix.hasAccuracy() || fix.accuracy > 25) return
        val ageMs = (SystemClock.elapsedRealtimeNanos() - fix.elapsedRealtimeNanos) / 1_000_000
        if (abs(ageMs) > 10_000) return
        val previous = lastFix
        if (previous != null) {
            val step = fix.distanceTo(previous).toDouble()
            // Ignore jitter while standing and jumps faster than a sprint (or,
            // riding, than a fast descent).
            val dt = (fix.elapsedRealtimeNanos - previous.elapsedRealtimeNanos) / 1e9
            val fastest = if (sport == Sport.RIDE) 25.0 else 12.0
            if (step < 2 || dt <= 0 || step / dt > fastest) return
            meters += step
            val t = movingSeconds + (SystemClock.elapsedRealtime() - lastTick) / 1000.0
            trail.addLast(t to meters)
            while (trail.size > 2 && t - trail.first().first > 30) trail.removeFirst()
        }
        lastFix = fix
    }

    // --- Bluetooth heart rate (service 0x180D, measurement 0x2A37) ---

    fun scan() {
        if (!hasBluetoothPermission()) { strapState = "未允许蓝牙"; return }
        val scanner = bluetooth?.takeIf { it.isEnabled }?.bluetoothLeScanner
        if (scanner == null) { strapState = "蓝牙未打开"; return }
        found = emptyList()
        scanning = true
        scanner.startScan(listOf(ScanFilter.Builder().setServiceUuid(ParcelUuid(HR_SERVICE)).build()),
            ScanSettings.Builder().setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY).build(), scanCallback)
        handler.postDelayed({ stopScan() }, 15_000)
    }

    fun stopScan() {
        if (!scanning) return
        scanning = false
        if (hasBluetoothPermission()) bluetooth?.bluetoothLeScanner?.stopScan(scanCallback)
    }

    private val scanCallback = object : ScanCallback() {
        override fun onScanResult(callbackType: Int, result: ScanResult) {
            val device = result.device
            val name = result.scanRecord?.deviceName ?: device.name ?: "心率设备"
            handler.post {
                if (found.none { it.first == device.address }) found = found + (device.address to name)
            }
        }
    }

    fun connect(address: String, name: String) {
        stopScan()
        if (!hasBluetoothPermission()) { strapState = "未允许蓝牙"; return }
        val device: BluetoothDevice = bluetooth?.getRemoteDevice(address) ?: return
        gatt?.close()
        strapState = "连接中"
        strapAddress = address
        strapName = name
        prefs.edit().putString("strapAddress", address).putString("strapName", name).apply()
        // autoConnect: pending until the strap is in range, and back after a drop.
        gatt = device.connectGatt(context, true, gattCallback, BluetoothDevice.TRANSPORT_LE)
    }

    fun forgetStrap() {
        gatt?.close()
        gatt = null
        strapAddress = null
        strapName = null
        strapState = "未连接"
        prefs.edit().remove("strapAddress").remove("strapName").apply()
    }

    private val gattCallback = object : BluetoothGattCallback() {
        override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int) {
            handler.post {
                if (g != gatt) return@post
                if (newState == BluetoothProfile.STATE_CONNECTED) {
                    strapState = "已连接"
                    g.discoverServices()
                } else if (newState == BluetoothProfile.STATE_DISCONNECTED) {
                    strapState = "已断开，正在重连"
                }
            }
        }

        override fun onServicesDiscovered(g: BluetoothGatt, status: Int) {
            val c = g.getService(HR_SERVICE)?.getCharacteristic(HR_MEASUREMENT) ?: return
            g.setCharacteristicNotification(c, true)
            val cccd = c.getDescriptor(CCCD) ?: return
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                g.writeDescriptor(cccd, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE)
            } else {
                @Suppress("DEPRECATION")
                cccd.value = BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
                @Suppress("DEPRECATION")
                g.writeDescriptor(cccd)
            }
        }

        override fun onCharacteristicChanged(g: BluetoothGatt, c: BluetoothGattCharacteristic, value: ByteArray) {
            if (c.uuid == HR_MEASUREMENT) handler.post { strapHeartRate(value) }
        }

        @Deprecated("Deprecated in Java")
        override fun onCharacteristicChanged(g: BluetoothGatt, c: BluetoothGattCharacteristic) {
            @Suppress("DEPRECATION")
            val value = c.value ?: return
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU && c.uuid == HR_MEASUREMENT) {
                handler.post { strapHeartRate(value) }
            }
        }
    }

    private fun strapHeartRate(data: ByteArray) {
        // Flags bit 0: the value is UInt16, else UInt8 (Heart Rate Measurement).
        if (data.isEmpty()) return
        val flags = data[0].toInt()
        val bpm = if (flags and 0x01 != 0) {
            if (data.size < 3) return
            (data[1].toInt() and 0xFF) or ((data[2].toInt() and 0xFF) shl 8)
        } else {
            if (data.size < 2) return
            data[1].toInt() and 0xFF
        }
        if (bpm <= 0) return  // no skin contact
        val now = SystemClock.elapsedRealtime()
        heartRate = bpm
        heartRateAt = now
        lastStrapSample = now
        heartRateSource = strapName ?: "心率带"
    }

    // --- Permissions ---

    fun hasLocationPermission(): Boolean = granted(Manifest.permission.ACCESS_FINE_LOCATION)

    fun hasBluetoothPermission(): Boolean = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
        granted(Manifest.permission.BLUETOOTH_SCAN) && granted(Manifest.permission.BLUETOOTH_CONNECT)
    } else {
        granted(Manifest.permission.ACCESS_FINE_LOCATION)
    }

    private fun granted(permission: String) =
        ContextCompat.checkSelfPermission(context, permission) == PackageManager.PERMISSION_GRANTED

    companion object {
        const val STATE_START = 0
        const val STATE_RUN = 1
        const val STATE_PAUSE = 2
        const val STATE_END = 3

        private val HR_SERVICE: UUID = UUID.fromString("0000180d-0000-1000-8000-00805f9b34fb")
        private val HR_MEASUREMENT: UUID = UUID.fromString("00002a37-0000-1000-8000-00805f9b34fb")
        private val CCCD: UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")

        /** Permissions a run asks for: location, and Bluetooth for straps. */
        val PERMISSIONS: Array<String> = buildList {
            add(Manifest.permission.ACCESS_FINE_LOCATION)
            add(Manifest.permission.ACCESS_COARSE_LOCATION)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                add(Manifest.permission.BLUETOOTH_SCAN)
                add(Manifest.permission.BLUETOOTH_CONNECT)
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) add(Manifest.permission.POST_NOTIFICATIONS)
        }.toTypedArray()
    }
}

/** 24.5 for 147 s/km (km/h), "--" when unknown. */
fun speedText(pace: Int): String = if (pace <= 0) "--" else "%.1f".format(3600.0 / pace)

/** 5'12" for 312 s/km. */
fun paceText(seconds: Int): String =
    if (seconds <= 0 || seconds >= 1800) "--'--\"" else "%d'%02d\"".format(seconds / 60, seconds % 60)

fun clockText(seconds: Int): String =
    if (seconds >= 3600) "%d:%02d:%02d".format(seconds / 3600, seconds / 60 % 60, seconds % 60)
    else "%d:%02d".format(seconds / 60, seconds % 60)

/**
 * Keeps the process in the foreground during a run so GPS keeps recording
 * with the screen off (iOS: background location updates). It only holds the
 * notification; [WorkoutStore] does the work.
 */
class WorkoutService : Service() {
    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val manager = getSystemService(NotificationManager::class.java)
        manager.createNotificationChannel(
            NotificationChannel(CHANNEL, "跑步", NotificationManager.IMPORTANCE_LOW))
        val open = PendingIntent.getActivity(this, 0,
            Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP),
            PendingIntent.FLAG_IMMUTABLE)
        val notification = Notification.Builder(this, CHANNEL)
            .setContentTitle("正在运动")
            .setContentText("距离、速度和心率会同步到眼镜")
            .setSmallIcon(android.R.drawable.ic_menu_mylocation)
            .setContentIntent(open)
            .setOngoing(true)
            .build()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            startForeground(ID, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_LOCATION)
        } else {
            startForeground(ID, notification)
        }
        return START_NOT_STICKY
    }

    companion object {
        private const val CHANNEL = "run"
        private const val ID = 1

        fun start(context: Context) {
            ContextCompat.startForegroundService(context, Intent(context, WorkoutService::class.java))
        }

        fun stop(context: Context) {
            context.stopService(Intent(context, WorkoutService::class.java))
        }
    }
}
