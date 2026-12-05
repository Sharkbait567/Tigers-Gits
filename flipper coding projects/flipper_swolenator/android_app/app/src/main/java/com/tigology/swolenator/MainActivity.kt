package com.tigology.swolenator

import android.Manifest
import android.annotation.SuppressLint
import android.app.AlertDialog
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.BluetoothStatusCodes
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanResult
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.graphics.Color
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.Gravity
import android.view.WindowManager
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import androidx.activity.ComponentActivity
import androidx.activity.result.contract.ActivityResultContracts
import androidx.core.content.ContextCompat
import androidx.health.connect.client.HealthConnectClient
import androidx.health.connect.client.PermissionController
import androidx.health.connect.client.permission.HealthPermission
import androidx.health.connect.client.records.StepsRecord
import androidx.health.connect.client.request.AggregateRequest
import androidx.health.connect.client.time.TimeRangeFilter
import androidx.lifecycle.lifecycleScope
import kotlinx.coroutines.launch
import java.time.Instant
import java.time.LocalDate
import java.time.ZoneId
import java.util.UUID

/**
 * Flipper Swolenator phone app.
 * Reads steps (watch via Health Connect, or the phone's own step sensor) and sends them to the
 * Flipper over its BLE serial service as ASCII lines:  S,<H|P>,<count>\n
 *  H = Health Connect steps today (Pixel Watch), P = phone step sensor (steps since boot).
 * UUIDs are from the Flipper firmware (serial_service_uuid.inc): the phone WRITES to the RX char.
 */
class MainActivity : ComponentActivity() {

    companion object {
        val SERVICE_UUID: UUID = UUID.fromString("8fe5b3d5-2e7f-4a98-2a48-7acc60fe0000")
        val RX_UUID: UUID = UUID.fromString("19ed82ae-ed21-4c9d-4145-228e62fe0000")
        const val SEND_MS = 3000L
        const val HC_MS = 10000L
    }

    // ---- state
    private val ui = Handler(Looper.getMainLooper())
    private var useWatch = true // true = Health Connect, false = phone sensor
    private var hcSteps: Long? = null
    private var hcNote = "not read yet"
    private var phoneSteps: Long? = null
    private var gatt: BluetoothGatt? = null
    private var rxChar: BluetoothGattCharacteristic? = null
    private var writing = false
    private var wantConnected = false
    private var linkState = "Not connected"
    private var lastSent = ""

    // ---- views
    private lateinit var statusTv: TextView
    private lateinit var stepsTv: TextView
    private lateinit var sourceBtn: Button
    private lateinit var connectBtn: Button

    private val hcPermissions = setOf(HealthPermission.getReadPermission(StepsRecord::class))

    private val btPermLauncher =
        registerForActivityResult(ActivityResultContracts.RequestMultiplePermissions()) { res ->
            if (res.values.all { it }) {
                startScan()
            } else {
                setLink("Bluetooth permission denied")
            }
            registerStepSensor()
        }

    private val hcPermLauncher =
        registerForActivityResult(PermissionController.createRequestPermissionResultContract()) { granted ->
            hcNote = if (granted.containsAll(hcPermissions)) "permission granted" else "permission not granted"
            lifecycleScope.launch { refreshHc() }
        }

    private val scanned = LinkedHashMap<String, BluetoothDevice>()
    private var scanning = false

    // ================================================================= lifecycle
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        buildUi()
        registerStepSensor()
        lifecycleScope.launch { refreshHc() }
        ui.postDelayed(sendLoop, SEND_MS)
        ui.postDelayed(hcLoop, HC_MS)
        render()
    }

    override fun onDestroy() {
        super.onDestroy()
        ui.removeCallbacksAndMessages(null)
        wantConnected = false
        closeGatt()
        (getSystemService(SENSOR_SERVICE) as SensorManager).unregisterListener(sensorListener)
        try { unregisterReceiver(bondReceiver) } catch (_: Exception) {}
    }

    // ================================================================= UI
    private fun buildUi() {
        val pad = (16 * resources.displayMetrics.density).toInt()
        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad * 2, pad, pad)
            setBackgroundColor(Color.parseColor("#12201E"))
        }
        fun text(size: Float, color: String = "#E8F0EE", bold: Boolean = false) = TextView(this).apply {
            textSize = size
            setTextColor(Color.parseColor(color))
            if (bold) setTypeface(typeface, android.graphics.Typeface.BOLD)
            setPadding(0, pad / 2, 0, pad / 2)
        }
        root.addView(text(26f, "#F2A93B", true).apply { this.text = "Flipper Swolenator" })
        statusTv = text(15f)
        root.addView(statusTv)
        stepsTv = text(20f, "#9AE6B4", true).apply { gravity = Gravity.START }
        root.addView(stepsTv)

        connectBtn = Button(this).apply {
            text = "Connect to Flipper"
            setOnClickListener { onConnectClicked() }
        }
        root.addView(connectBtn)

        sourceBtn = Button(this).apply {
            setOnClickListener {
                useWatch = !useWatch
                if (!useWatch) registerStepSensor()
                render()
            }
        }
        root.addView(sourceBtn)

        root.addView(Button(this).apply {
            text = "Allow watch steps (Health Connect)"
            setOnClickListener { requestHealthConnect() }
        })
        root.addView(text(13f, "#9FB3AE").apply {
            this.text = "On the Flipper: open Flipper Swolenator, Phone Link, press OK. " +
                "Pixel Watch steps reach Health Connect with a delay of a few minutes " +
                "(sync from the Fitbit / Pixel Watch app), so use the phone sensor source for live counting."
        })
        setContentView(ScrollView(this).apply { addView(root) })
    }

    private fun render() {
        sourceBtn.text = if (useWatch) "Source: Watch (Health Connect), tap to switch" else "Source: Phone step sensor, tap to switch"
        statusTv.text = "Link: $linkState"
        val hc = hcSteps?.toString() ?: "n/a"
        val ph = phoneSteps?.toString() ?: "n/a"
        stepsTv.text = "Watch today: $hc  ($hcNote)\nPhone counter: $ph\nLast sent: ${if (lastSent.isEmpty()) "-" else lastSent}"
        connectBtn.text = if (wantConnected) "Disconnect" else "Connect to Flipper"
    }

    private fun setLink(s: String) {
        linkState = s
        ui.post { render() }
    }

    // ================================================================= step sources
    private val sensorListener = object : SensorEventListener {
        override fun onSensorChanged(e: SensorEvent) {
            phoneSteps = e.values[0].toLong()
        }
        override fun onAccuracyChanged(s: Sensor?, a: Int) {}
    }
    private var sensorRegistered = false

    private fun registerStepSensor() {
        if (sensorRegistered) return
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.ACTIVITY_RECOGNITION) != PackageManager.PERMISSION_GRANTED) return
        val sm = getSystemService(SENSOR_SERVICE) as SensorManager
        val sensor = sm.getDefaultSensor(Sensor.TYPE_STEP_COUNTER) ?: return
        sensorRegistered = sm.registerListener(sensorListener, sensor, SensorManager.SENSOR_DELAY_UI)
    }

    private fun requestHealthConnect() {
        when (HealthConnectClient.getSdkStatus(this)) {
            HealthConnectClient.SDK_AVAILABLE -> hcPermLauncher.launch(hcPermissions)
            HealthConnectClient.SDK_UNAVAILABLE_PROVIDER_UPDATE_REQUIRED -> hcNote = "update Health Connect"
            else -> hcNote = "Health Connect not available"
        }
        render()
    }

    private suspend fun refreshHc() {
        if (HealthConnectClient.getSdkStatus(this) != HealthConnectClient.SDK_AVAILABLE) {
            hcNote = "Health Connect not available"
            render()
            return
        }
        try {
            val client = HealthConnectClient.getOrCreate(this)
            val granted = client.permissionController.getGrantedPermissions()
            if (!granted.containsAll(hcPermissions)) {
                hcNote = "tap Allow watch steps"
            } else {
                val start = LocalDate.now().atStartOfDay(ZoneId.systemDefault()).toInstant()
                val resp = client.aggregate(
                    AggregateRequest(setOf(StepsRecord.COUNT_TOTAL), TimeRangeFilter.between(start, Instant.now()))
                )
                hcSteps = resp[StepsRecord.COUNT_TOTAL] ?: 0L
                hcNote = "ok"
            }
        } catch (e: Exception) {
            hcNote = "error: ${e.javaClass.simpleName}"
        }
        render()
    }

    private val hcLoop = object : Runnable {
        override fun run() {
            lifecycleScope.launch { refreshHc() }
            ui.postDelayed(this, HC_MS)
        }
    }

    // ================================================================= send loop
    private val sendLoop = object : Runnable {
        override fun run() {
            val src = if (useWatch) 'H' else 'P'
            val v = if (useWatch) hcSteps else phoneSteps
            if (v != null && rxChar != null) {
                val line = "S,$src,$v\n"
                if (writeLine(line)) lastSent = line.trim()
            }
            render()
            ui.postDelayed(this, SEND_MS)
        }
    }

    // ================================================================= Bluetooth
    private fun requiredBtPermissions(): Array<String> {
        val l = ArrayList<String>()
        if (Build.VERSION.SDK_INT >= 31) {
            l.add(Manifest.permission.BLUETOOTH_SCAN)
            l.add(Manifest.permission.BLUETOOTH_CONNECT)
        } else {
            l.add(Manifest.permission.ACCESS_FINE_LOCATION)
        }
        l.add(Manifest.permission.ACTIVITY_RECOGNITION)
        return l.toTypedArray()
    }

    private fun hasBtPermissions() = requiredBtPermissions().all {
        ContextCompat.checkSelfPermission(this, it) == PackageManager.PERMISSION_GRANTED
    }

    private fun adapter(): BluetoothAdapter? = (getSystemService(Context.BLUETOOTH_SERVICE) as BluetoothManager).adapter

    private fun onConnectClicked() {
        if (wantConnected) {
            wantConnected = false
            closeGatt()
            setLink("Not connected")
            return
        }
        if (!hasBtPermissions()) {
            btPermLauncher.launch(requiredBtPermissions())
            return
        }
        startScan()
    }

    @SuppressLint("MissingPermission")
    private fun startScan() {
        val ad = adapter()
        if (ad == null || !ad.isEnabled) {
            setLink("Turn Bluetooth on")
            return
        }
        scanned.clear()
        // Flippers already paired with this phone (e.g. through the Flipper mobile app)
        ad.bondedDevices.filter { (it.name ?: "").startsWith("Flipper") }.forEach { scanned[it.address] = it }
        val scanner = ad.bluetoothLeScanner
        if (scanner == null) {
            setLink("No BLE scanner")
            return
        }
        scanning = true
        setLink("Scanning for Flippers (7 s)...")
        scanner.startScan(scanCb)
        ui.postDelayed({
            if (scanning) {
                scanning = false
                try { scanner.stopScan(scanCb) } catch (_: Exception) {}
                showPicker()
            }
        }, 7000)
    }

    private val scanCb = object : ScanCallback() {
        @SuppressLint("MissingPermission")
        override fun onScanResult(type: Int, r: ScanResult) {
            val name = r.scanRecord?.deviceName ?: r.device.name ?: return
            if (name.startsWith("Flipper")) scanned[r.device.address] = r.device
        }
        override fun onScanFailed(code: Int) {
            scanning = false
            setLink("Scan failed ($code)")
        }
    }

    @SuppressLint("MissingPermission")
    private fun showPicker() {
        if (scanned.isEmpty()) {
            setLink("No Flipper found. Is Phone Link started on the Flipper?")
            return
        }
        val devs = scanned.values.toList()
        val names = devs.map { "${it.name ?: "Flipper"}  (${it.address})" }.toTypedArray()
        AlertDialog.Builder(this)
            .setTitle("Choose your Flipper")
            .setItems(names) { _, i -> connect(devs[i]) }
            .setNegativeButton("Cancel") { _, _ -> setLink("Not connected") }
            .show()
    }

    private val bondReceiver = object : BroadcastReceiver() {
        @SuppressLint("MissingPermission")
        override fun onReceive(c: Context, i: Intent) {
            val dev = if (Build.VERSION.SDK_INT >= 33)
                i.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE, BluetoothDevice::class.java)
            else @Suppress("DEPRECATION") i.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE)
            val state = i.getIntExtra(BluetoothDevice.EXTRA_BOND_STATE, BluetoothDevice.ERROR)
            if (dev == null || dev.address != pendingBond?.address) return
            when (state) {
                BluetoothDevice.BOND_BONDED -> { pendingBond = null; gattConnect(dev) }
                BluetoothDevice.BOND_NONE -> { pendingBond = null; wantConnected = false; setLink("Pairing failed or refused") }
            }
        }
    }
    private var pendingBond: BluetoothDevice? = null
    private var bondRegistered = false

    @SuppressLint("MissingPermission")
    private fun connect(dev: BluetoothDevice) {
        wantConnected = true
        if (dev.bondState == BluetoothDevice.BOND_BONDED) {
            gattConnect(dev)
            return
        }
        // The Flipper's serial characteristics need an encrypted link: pair first (it shows a PIN).
        if (!bondRegistered) {
            ContextCompat.registerReceiver(
                this, bondReceiver, IntentFilter(BluetoothDevice.ACTION_BOND_STATE_CHANGED), ContextCompat.RECEIVER_EXPORTED
            )
            bondRegistered = true
        }
        pendingBond = dev
        setLink("Pairing: enter the PIN shown on the Flipper")
        if (!dev.createBond()) {
            pendingBond = null
            wantConnected = false
            setLink("Could not start pairing")
        }
    }

    @SuppressLint("MissingPermission")
    private fun gattConnect(dev: BluetoothDevice) {
        setLink("Connecting to ${dev.name ?: dev.address}...")
        closeGatt()
        gatt = dev.connectGatt(this, false, gattCb, BluetoothDevice.TRANSPORT_LE)
    }

    @SuppressLint("MissingPermission")
    private fun closeGatt() {
        rxChar = null
        writing = false
        gatt?.let { try { it.disconnect(); it.close() } catch (_: Exception) {} }
        gatt = null
    }

    private val gattCb = object : BluetoothGattCallback() {
        @SuppressLint("MissingPermission")
        override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int) {
            if (newState == BluetoothProfile.STATE_CONNECTED) {
                setLink("Connected, finding service...")
                g.discoverServices()
            } else if (newState == BluetoothProfile.STATE_DISCONNECTED) {
                rxChar = null
                writing = false
                setLink(if (wantConnected) "Lost link, retrying..." else "Not connected")
                if (wantConnected) ui.postDelayed({ if (wantConnected) try { g.connect() } catch (_: Exception) {} }, 3000)
            }
        }

        override fun onServicesDiscovered(g: BluetoothGatt, status: Int) {
            val c = g.getService(SERVICE_UUID)?.getCharacteristic(RX_UUID)
            if (c == null) {
                setLink("Flipper serial service not found. Start Phone Link on the Flipper first.")
                return
            }
            rxChar = c
            setLink("LINKED to Flipper")
        }

        override fun onCharacteristicWrite(g: BluetoothGatt, c: BluetoothGattCharacteristic, status: Int) {
            writing = false
            if (status != BluetoothGatt.GATT_SUCCESS) setLink("Write failed ($status)")
        }
    }

    @SuppressLint("MissingPermission")
    @Suppress("DEPRECATION")
    private fun writeLine(line: String): Boolean {
        val g = gatt ?: return false
        val c = rxChar ?: return false
        if (writing) return false
        val data = line.toByteArray(Charsets.US_ASCII)
        writing = true
        val ok = if (Build.VERSION.SDK_INT >= 33) {
            g.writeCharacteristic(c, data, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT) == BluetoothStatusCodes.SUCCESS
        } else {
            c.writeType = BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT
            c.value = data
            g.writeCharacteristic(c)
        }
        if (!ok) writing = false
        return ok
    }
}
