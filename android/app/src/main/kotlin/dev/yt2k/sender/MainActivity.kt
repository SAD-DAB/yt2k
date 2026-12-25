/* SPDX-License-Identifier: GPL-3.0-or-later */
package dev.yt2k.sender

import android.Manifest
import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.media.projection.MediaProjectionManager
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.view.View
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.TextView
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat

class MainActivity : AppCompatActivity() {

    private lateinit var txtStatus: TextView
    private lateinit var txtTelemetry: TextView
    private lateinit var txtError: TextView
    private lateinit var btnStart: Button
    private lateinit var btnStop: Button
    private lateinit var btnReset: Button
    private lateinit var btnOpenWeb: Button
    private lateinit var edtHost: EditText
    private lateinit var edtStreamPort: EditText
    private lateinit var edtWebPort: EditText
    private lateinit var edtToken: EditText
    private lateinit var chkTakeover: CheckBox

    private val permLauncher = registerForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions(),
    ) { grants ->
        val audioOk = grants[Manifest.permission.RECORD_AUDIO] == true ||
            ContextCompat.checkSelfPermission(this, Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED
        if (audioOk) {
            launchProjectionPrompt()
        } else {
            Toast.makeText(this, "RECORD_AUDIO permission is required by Android for internal playback capture", Toast.LENGTH_LONG).show()
        }
    }

    private val projLauncher = registerForActivityResult(
        ActivityResultContracts.StartActivityForResult(),
    ) { res ->
        val data = res.data
        if (res.resultCode == Activity.RESULT_OK && data != null) {
            val svc = Intent(this, StreamForegroundService::class.java).apply {
                action = StreamForegroundService.ACTION_START
                putExtra(StreamForegroundService.EXTRA_RESULT_CODE, res.resultCode)
                putExtra(StreamForegroundService.EXTRA_PROJECTION_DATA, data)
            }
            ContextCompat.startForegroundService(this, svc)
        } else {
            Toast.makeText(this, "Capture cancelled", Toast.LENGTH_SHORT).show()
        }
    }

    private val stateListener: (StreamUiState) -> Unit = { st ->
        runOnUiThread { renderState(st) }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)

        txtStatus = findViewById(R.id.txtStatus)
        txtTelemetry = findViewById(R.id.txtTelemetry)
        txtError = findViewById(R.id.txtError)
        btnStart = findViewById(R.id.btnStart)
        btnStop = findViewById(R.id.btnStop)
        btnReset = findViewById(R.id.btnReset)
        btnOpenWeb = findViewById(R.id.btnOpenWeb)
        edtHost = findViewById(R.id.edtHost)
        edtStreamPort = findViewById(R.id.edtStreamPort)
        edtWebPort = findViewById(R.id.edtWebPort)
        edtToken = findViewById(R.id.edtToken)
        chkTakeover = findViewById(R.id.chkTakeover)

        val cfg = Prefs.load(this)
        edtHost.setText(cfg.host)
        edtStreamPort.setText(cfg.streamPort.toString())
        edtWebPort.setText(cfg.webPort.toString())
        edtToken.setText(cfg.tokenHex)
        chkTakeover.isChecked = cfg.takeover

        btnStart.setOnClickListener {
            if (saveAndValidateConfig() != null) {
                requestPermissionsThenCapture()
            }
        }
        btnStop.setOnClickListener {
            startService(Intent(this, StreamForegroundService::class.java).setAction(StreamForegroundService.ACTION_STOP))
        }
        btnReset.setOnClickListener {
            startService(Intent(this, StreamForegroundService::class.java).setAction(StreamForegroundService.ACTION_RESET))
        }
        btnOpenWeb.setOnClickListener {
            val host = edtHost.text.toString().trim()
            val wp = edtWebPort.text.toString().toIntOrNull() ?: 9248
            if (host.isEmpty()) {
                Toast.makeText(this, "Enter PS5 IP first", Toast.LENGTH_SHORT).show()
                return@setOnClickListener
            }
            saveCurrentFieldsLoose()
            val url = Uri.parse("https://$host:$wp/")
            startActivity(Intent(Intent.ACTION_VIEW, url))
        }
    }

    override fun onStart() {
        super.onStart()
        StreamStateHub.addListener(stateListener)
    }

    override fun onStop() {
        StreamStateHub.removeListener(stateListener)
        super.onStop()
    }

    private fun saveCurrentFieldsLoose() {
        Prefs.save(
            this,
            AppConfig(
                host = edtHost.text.toString().trim(),
                streamPort = edtStreamPort.text.toString().toIntOrNull() ?: 9246,
                webPort = edtWebPort.text.toString().toIntOrNull() ?: 9248,
                tokenHex = edtToken.text.toString().trim(),
                takeover = chkTakeover.isChecked,
            ),
        )
    }

    private fun saveAndValidateConfig(): AppConfig? {
        val host = edtHost.text.toString().trim()
        val sp = edtStreamPort.text.toString().toIntOrNull() ?: 0
        val wp = edtWebPort.text.toString().toIntOrNull() ?: 0
        val tok = edtToken.text.toString().trim()
        if (host.isEmpty()) {
            Toast.makeText(this, "Enter PS5 IP (LAN or Tailscale)", Toast.LENGTH_SHORT).show()
            return null
        }
        if (sp !in 1..65535 || wp !in 1..65535) {
            Toast.makeText(this, "Ports must be 1..65535", Toast.LENGTH_SHORT).show()
            return null
        }
        if (tok.isNotEmpty() && YtmProto.hexToBytes(tok) == null) {
            Toast.makeText(this, "Leave token blank (if TCP auth is off) or enter 64 hex characters", Toast.LENGTH_LONG).show()
            return null
        }
        val cfg = AppConfig(host, sp, wp, tok, chkTakeover.isChecked)
        Prefs.save(this, cfg)
        return cfg
    }

    private fun requestPermissionsThenCapture() {
        val missing = mutableListOf<String>()
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            missing.add(Manifest.permission.RECORD_AUDIO)
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
            ContextCompat.checkSelfPermission(this, Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED
        ) {
            missing.add(Manifest.permission.POST_NOTIFICATIONS)
        }
        if (missing.isNotEmpty()) {
            permLauncher.launch(missing.toTypedArray())
        } else {
            launchProjectionPrompt()
        }
    }

    private fun launchProjectionPrompt() {
        val mpm = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
        projLauncher.launch(mpm.createScreenCaptureIntent())
    }

    private fun renderState(st: StreamUiState) {
        val color = when {
            st.connected && !st.silenceMode -> 0xFF34D399.toInt()
            st.connected -> 0xFFFBBF24.toInt()
            st.running -> 0xFF22D3EE.toInt()
            st.lastError != null -> 0xFFFB7185.toInt()
            else -> 0xFF8E9BB3.toInt()
        }
        txtStatus.setTextColor(color)
        txtStatus.text = if (st.connected && st.silenceMode) "${st.status} (silence)" else st.status
        btnStart.isEnabled = !st.running
        btnStop.isEnabled = st.running
        btnReset.isEnabled = st.running && st.connected

        val cap = if (st.captureRate > 0) "${st.captureRate} Hz" else "—"
        val ppmStr = if (st.connected) "${if (st.ppm >= 0) "+" else ""}${st.ppm} ppm" else "—"
        txtTelemetry.text = "Buffer: ${st.qMs} ms   Drift: $ppmStr\nUnderruns: ${st.underruns}   Overflows: ${st.overflows}   Cap: $cap"

        if (!st.lastError.isNullOrBlank()) {
            txtError.visibility = View.VISIBLE
            txtError.text = st.lastError
        } else {
            txtError.visibility = View.GONE
        }
    }
}
