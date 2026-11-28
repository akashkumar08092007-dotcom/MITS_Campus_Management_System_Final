package com.mits.smsgateway

import android.Manifest
import android.app.Activity
import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.telephony.SmsManager
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.unit.dp
import androidx.core.content.ContextCompat
import com.mits.smsgateway.ui.theme.MITSSMSGatewayTheme
import org.json.JSONObject
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

class MainActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContent {
            MITSSMSGatewayTheme {
                SmsGatewayScreen()
            }
        }
    }
}

private val gatewayExecutor = Executors.newSingleThreadScheduledExecutor()
private val gatewayRunning = AtomicBoolean(false)
private val smsJobInFlight = AtomicBoolean(false)
@Volatile private var gatewayFuture: ScheduledFuture<*>? = null

private fun backendRequest(
    baseUrl: String,
    gatewayToken: String? = null,
    method: String = "GET",
    path: String,
    body: JSONObject? = null
): JSONObject {
    val url = URL(baseUrl.trim().trimEnd('/') + path)
    val connection = url.openConnection() as HttpURLConnection
    try {
        connection.requestMethod = method
        connection.connectTimeout = 6_000
        connection.readTimeout = 12_000
        connection.setRequestProperty("Accept", "application/json")
        if (!gatewayToken.isNullOrBlank()) {
            connection.setRequestProperty("Authorization", "Bearer $gatewayToken")
        }
        if (body != null) {
            connection.doOutput = true
            connection.setRequestProperty("Content-Type", "application/json; charset=utf-8")
            connection.outputStream.use { it.write(body.toString().toByteArray(Charsets.UTF_8)) }
        }
        val code = connection.responseCode
        val stream = if (code in 200..299) connection.inputStream else connection.errorStream
        val responseText = stream?.bufferedReader()?.use { it.readText() } ?: "{}"
        if (code !in 200..299) {
            val message = try { JSONObject(responseText).optString("error", "HTTP $code") }
                            catch (_: Exception) { "HTTP $code" }
            throw IllegalStateException(message)
        }
        return JSONObject(responseText)
    } finally {
        connection.disconnect()
    }
}

private fun normalizeIndianMobile(value: String): String? {
    val digits = value.filter { it.isDigit() }
    val tenDigits = when {
        digits.length == 10 -> digits
        digits.length == 12 && digits.startsWith("91") -> digits.substring(2)
        else -> return null
    }
    if (tenDigits[0] !in '6'..'9') return null
    return "+91$tenDigits"
}

@Composable
private fun SmsGatewayScreen() {
    val context = LocalContext.current
    val appContext = context.applicationContext
    val mainHandler = remember { Handler(Looper.getMainLooper()) }

    var backendUrl by remember { mutableStateOf("") }
    var gatewayToken by remember { mutableStateOf("") }
    var testNumber by remember { mutableStateOf("") }
    var status by remember { mutableStateOf("Gateway stopped. No SMS will be sent.") }
    var connected by remember { mutableStateOf(false) }
    var autoSendEnabled by remember { mutableStateOf(false) }
    var running by remember { mutableStateOf(false) }
    var testing by remember { mutableStateOf(false) }
    var confirmTest by remember { mutableStateOf(false) }
    val smsPermissionLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.RequestPermission()
    ) { granted ->
        status = if (granted) "SMS permission granted. Tap Start Gateway or Send Test SMS again." else "SMS permission denied. Enable it in Android settings to use the gateway."
    }

    fun postStatus(message: String) {
        mainHandler.post { status = message }
    }

    fun reportResult(jobId: Int, claimToken: String, success: Boolean, error: String = "") {
        gatewayExecutor.execute {
            val payload = JSONObject().apply {
                put("id", jobId)
                put("claim_token", claimToken)
                put("status", if (success) "SENT" else "FAILED")
                if (!success) put("error", error.take(500))
            }
            var acknowledged = false
            var lastError = "Backend acknowledgement not received"
            repeat(3) { attempt ->
                if (!acknowledged) {
                    try {
                        val response = backendRequest(
                            backendUrl, gatewayToken, "POST", "/api/sms/result", payload
                        )
                        acknowledged = response.optBoolean("updated", false)
                        if (!acknowledged) lastError = "Backend did not confirm SMS result"
                    } catch (e: Exception) {
                        lastError = e.message ?: "SMS result report failed"
                        if (attempt < 2) Thread.sleep(900L)
                    }
                }
            }
            smsJobInFlight.set(false)
            postStatus(
                when {
                    acknowledged && success -> "Job $jobId: accepted by Android SMS service; backend updated."
                    acknowledged -> "Job $jobId: send failed; backend recorded the retry state."
                    else -> "Job $jobId: SMS result could not be confirmed. Check backend queue before retrying. $lastError"
                }
            )
        }
    }

    fun sendClaimedSms(jobId: Int, claimToken: String, destination: String, message: String) {
        val normalizedNumber = normalizeIndianMobile(destination)
        if (normalizedNumber == null) {
            reportResult(jobId, claimToken, false, "Invalid Indian mobile number")
            postStatus("Job $jobId rejected: invalid Indian mobile number.")
            return
        }
        try {
            val manager = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                val subscriptionId = SmsManager.getDefaultSmsSubscriptionId()
                appContext.getSystemService(SmsManager::class.java)
                    .createForSubscriptionId(subscriptionId)
            } else {
                @Suppress("DEPRECATION")
                SmsManager.getDefault()
            }
            val parts = manager.divideMessage(message)
            if (parts.isNullOrEmpty()) throw IllegalArgumentException("SMS message is empty")

            val action = "${appContext.packageName}.SMS_SENT.$jobId"
            val remaining = AtomicInteger(parts.size)
            val anyPartFailed = AtomicBoolean(false)
            val receiver = object : BroadcastReceiver() {
                override fun onReceive(receiverContext: Context?, intent: Intent?) {
                    if (resultCode != Activity.RESULT_OK) anyPartFailed.set(true)
                    if (remaining.decrementAndGet() == 0) {
                        try { appContext.unregisterReceiver(this) } catch (_: Exception) { }
                        val success = !anyPartFailed.get()
                        reportResult(
                            jobId,
                            claimToken,
                            success,
                            if (success) "" else "One or more SMS parts failed"
                        )
                    }
                }
            }

            ContextCompat.registerReceiver(
                appContext,
                receiver,
                IntentFilter(action),
                ContextCompat.RECEIVER_NOT_EXPORTED
            )
            val sentIntents = ArrayList<PendingIntent>(parts.size)
            parts.forEachIndexed { index, _ ->
                val intent = Intent(action).setPackage(appContext.packageName)
                val requestCode = ((jobId * 31L + index).and(0x7fffffffL)).toInt()
                sentIntents.add(
                    PendingIntent.getBroadcast(
                        appContext,
                        requestCode,
                        intent,
                        PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
                    )
                )
            }
            postStatus("Sending SMS job $jobId using the default SIM…")
            if (parts.size == 1) {
                manager.sendTextMessage(normalizedNumber, null, message, sentIntents[0], null)
            } else {
                manager.sendMultipartTextMessage(normalizedNumber, null, parts, sentIntents, null)
            }
        } catch (e: Exception) {
            reportResult(jobId, claimToken, false, e.message ?: "SmsManager error")
            postStatus("Job $jobId failed: ${e.message ?: "SMS error"}")
        }
    }

    fun testBackend() {
        if (backendUrl.isBlank() || gatewayToken.isBlank()) {
            status = "Enter the backend URL and SMS gateway token first."
            connected = false
            return
        }
        testing = true
        status = "Checking backend and gateway token…"
        val url = backendUrl
        val key = gatewayToken
        gatewayExecutor.execute {
            try {
                val response = backendRequest(url, key, path = "/api/sms/status")
                val enabled = response.optBoolean("auto_send_enabled", false)
                mainHandler.post {
                    connected = response.optBoolean("authorized", false)
                    autoSendEnabled = enabled
                    testing = false
                    status = if (connected && enabled) {
                        "Connected and authorized. Automatic sending is enabled on the backend."
                    } else if (connected) {
                        "Connected and authorized, but automatic sending is disabled on the backend."
                    } else {
                        "Backend did not confirm gateway authorization."
                    }
                }
            } catch (e: Exception) {
                mainHandler.post {
                    connected = false
                    autoSendEnabled = false
                    testing = false
                    status = "Connection/authentication failed: ${e.message}"
                }
            }
        }
    }

    fun startGateway() {
        if (!connected || !autoSendEnabled) {
            status = "Test the backend first. Auto-send must be enabled on the Mac."
            return
        }
        if (ContextCompat.checkSelfPermission(appContext, Manifest.permission.SEND_SMS)
            != PackageManager.PERMISSION_GRANTED) {
            smsPermissionLauncher.launch(Manifest.permission.SEND_SMS)
            return
        }
        if (!gatewayRunning.compareAndSet(false, true)) return
        running = true
        status = "Gateway running. Checking the SMS queue…"
        val url = backendUrl
        val key = gatewayToken
        gatewayFuture = gatewayExecutor.scheduleWithFixedDelay({
            if (!gatewayRunning.get() || smsJobInFlight.get()) return@scheduleWithFixedDelay
            try {
                val job = backendRequest(url, key, path = "/api/sms/next")
                if (job.optBoolean("available", false)) {
                    val id = job.getInt("id")
                    val claim = job.getString("claim_token")
                    val destination = job.getString("destination")
                    val body = job.getString("body")
                    if (smsJobInFlight.compareAndSet(false, true)) {
                        sendClaimedSms(id, claim, destination, body)
                        // If Android never invokes the sent callback, do not leave this app wedged.
                        gatewayExecutor.schedule({
                            if (smsJobInFlight.compareAndSet(true, false)) {
                                reportResult(id, claim, false, "SMS sent callback timed out")
                                postStatus("Job $id timed out waiting for Android SMS callback; backend retry state requested.")
                            }
                        }, 100, TimeUnit.SECONDS)
                    }
                } else {
                    postStatus("Gateway active. Waiting for SMS jobs…")
                }
            } catch (e: Exception) {
                postStatus("Gateway error: ${e.message}")
                if (e.message?.contains("disabled by server configuration", true) == true) {
                    gatewayRunning.set(false)
                    mainHandler.post { running = false }
                }
            }
        }, 0, 5, TimeUnit.SECONDS)
    }

    fun stopGateway() {
        gatewayRunning.set(false)
        gatewayFuture?.cancel(false)
        gatewayFuture = null
        running = false
        status = if (smsJobInFlight.get()) {
            "Gateway stopped. The current SMS result is still being reported."
        } else {
            "Gateway stopped. No new SMS jobs will be claimed."
        }
    }

    DisposableEffect(Unit) {
        onDispose { stopGateway() }
    }

    Scaffold { padding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(padding)
                .verticalScroll(rememberScrollState())
                .padding(20.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp)
        ) {
            Text("MITS SMS Gateway", style = MaterialTheme.typography.headlineMedium)
            Text("POCO Pad 5G • Jio SIM", style = MaterialTheme.typography.bodyMedium)
            Text(
                "Keep this screen open while the gateway is running. Standard Jio SMS charges may apply.",
                style = MaterialTheme.typography.bodySmall
            )
            HorizontalDivider()
            Text("Backend configuration", style = MaterialTheme.typography.titleMedium)
            OutlinedTextField(
                value = backendUrl,
                onValueChange = { backendUrl = it.trim() },
                label = { Text("Backend URL") },
                placeholder = { Text("http://MAC-LAN-IP:18080 or HTTPS demo URL") },
                modifier = Modifier.fillMaxWidth(),
                singleLine = true,
                enabled = !running
            )
            OutlinedTextField(
                value = gatewayToken,
                onValueChange = { gatewayToken = it },
                label = { Text("SMS gateway token") },
                visualTransformation = PasswordVisualTransformation(),
                modifier = Modifier.fillMaxWidth(),
                singleLine = true,
                enabled = !running
            )
            Button(
                onClick = { testBackend() },
                enabled = !testing && !running,
                modifier = Modifier.fillMaxWidth()
            ) { Text(if (testing) "Checking…" else "Test Backend & Token") }
            Text(
                when {
                    !connected -> "Backend: not verified"
                    connected && autoSendEnabled -> "Backend: authorized • auto-send enabled"
                    else -> "Backend: authorized • auto-send disabled"
                },
                style = MaterialTheme.typography.bodyMedium
            )
            HorizontalDivider()
            Text("Automatic gateway", style = MaterialTheme.typography.titleMedium)
            Button(
                onClick = { startGateway() },
                enabled = !running && connected && autoSendEnabled,
                modifier = Modifier.fillMaxWidth()
            ) { Text("Start Gateway") }
            OutlinedButton(
                onClick = { stopGateway() },
                enabled = running,
                modifier = Modifier.fillMaxWidth()
            ) { Text("Stop Gateway") }
            Card(Modifier.fillMaxWidth()) {
                Column(Modifier.padding(16.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                    Text("Gateway status", style = MaterialTheme.typography.titleMedium)
                    Text(status)
                }
            }
            HorizontalDivider()
            Text("Manual SMS test", style = MaterialTheme.typography.titleMedium)
            OutlinedTextField(
                value = testNumber,
                onValueChange = { testNumber = it },
                label = { Text("Your test mobile number") },
                placeholder = { Text("+91XXXXXXXXXX") },
                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Phone),
                modifier = Modifier.fillMaxWidth()
            )
            Button(
                onClick = { confirmTest = true },
                enabled = !running && !testing,
                modifier = Modifier.fillMaxWidth()
            ) { Text("Send Test SMS") }
            Text(
                "The app reports the Android SMS-sent callback. This does not prove the recipient received the message.",
                style = MaterialTheme.typography.bodySmall
            )
        }
    }

    if (confirmTest) {
        AlertDialog(
            onDismissRequest = { confirmTest = false },
            title = { Text("Confirm test SMS") },
            text = { Text("Send a short test message to ${testNumber.trim()} using the default SIM?") },
            confirmButton = {
                TextButton(onClick = {
                    confirmTest = false
                    val number = normalizeIndianMobile(testNumber)
                    if (number == null) {
                        status = "Enter a valid Indian mobile number."
                    } else if (ContextCompat.checkSelfPermission(appContext, Manifest.permission.SEND_SMS)
                        != PackageManager.PERMISSION_GRANTED) {
                        smsPermissionLauncher.launch(Manifest.permission.SEND_SMS)
                    } else {
                        try {
                            val manager = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                                val subId = SmsManager.getDefaultSmsSubscriptionId()
                                appContext.getSystemService(SmsManager::class.java).createForSubscriptionId(subId)
                            } else {
                                @Suppress("DEPRECATION")
                                SmsManager.getDefault()
                            }
                            manager.sendTextMessage(number, null, "MITS SMS Gateway test message.", null, null)
                            status = "Test SMS submitted to Android's SMS service."
                        } catch (e: Exception) {
                            status = "Test SMS failed: ${e.message}"
                        }
                    }
                }) { Text("Send") }
            },
            dismissButton = { TextButton(onClick = { confirmTest = false }) { Text("Cancel") } }
        )
    }
}
