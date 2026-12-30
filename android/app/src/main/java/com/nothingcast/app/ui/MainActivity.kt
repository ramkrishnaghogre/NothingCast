package com.nothingcast.app.ui

import android.Manifest
import android.app.Activity
import android.content.Intent
import android.content.pm.PackageManager
import android.media.projection.MediaProjectionConfig
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.animateColorAsState
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.*
import androidx.compose.material.icons.rounded.*
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.core.content.ContextCompat
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.lifecycleScope
import com.google.mlkit.vision.codescanner.GmsBarcodeScanning
import com.nothingcast.app.capture.ProjectionService
import com.nothingcast.app.net.DiscoveredHost
import com.nothingcast.app.net.Discovery
import com.nothingcast.app.net.PairedLaptop
import com.nothingcast.app.net.Protocol
import com.nothingcast.app.net.TrustStore
import com.nothingcast.app.ui.theme.NothingCastTheme

internal data class PendingTarget(
    val host: String,
    val port: Int,
    val name: String,
    val hostId: String,
    val pin: String?
)

class MainActivity : ComponentActivity() {

    private lateinit var discovery: Discovery
    private lateinit var trustStore: TrustStore

    private var pendingTarget: PendingTarget? = null
    private var lastAttemptedTarget: PendingTarget? = null
    private val pairedListState = mutableStateOf<List<PairedLaptop>>(emptyList())
    private val settingsState = mutableStateOf(CastSettings())
    private val snackbarMessage = mutableStateOf<String?>(null)
    private val pinPromptTarget = mutableStateOf<PendingTarget?>(null)
    private val pinPromptError = mutableStateOf<String?>(null)
    private val pinLockoutUntilMs = mutableStateOf(0L)

    private val permissionsLauncher = registerForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions()
    ) {
        // Proceed with projection request even if RECORD_AUDIO was declined (video-only fallback)
        launchScreenCapturePrompt()
    }

    private val mediaProjectionLauncher = registerForActivityResult(
        ActivityResultContracts.StartActivityForResult()
    ) { res ->
        val target = pendingTarget ?: return@registerForActivityResult
        pendingTarget = null
        lastAttemptedTarget = target
        if (res.resultCode == Activity.RESULT_OK && res.data != null) {
            ProjectionService.start(
                context = this,
                resultCode = res.resultCode,
                data = res.data!!,
                host = target.host,
                port = target.port,
                name = target.name,
                hostId = target.hostId,
                pin = target.pin
            )
        } else {
            snackbarMessage.value = "Screen sharing cancelled"
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()

        trustStore = TrustStore(this)
        discovery = Discovery(this, lifecycleScope)
        settingsState.value = CastSettings.load(this)
        pairedListState.value = trustStore.getAll()

        handleDeepLink(intent)

        setContent {
            NothingCastTheme {
                val discovered by discovery.hosts.collectAsStateWithLifecycle()
                val status by CastState.status.collectAsStateWithLifecycle()
                val paired by remember { pairedListState }
                val settings by remember { settingsState }
                val snack by remember { snackbarMessage }
                val pinTarget by remember { pinPromptTarget }
                val pinErr by remember { pinPromptError }
                val pinLockUntil by remember { pinLockoutUntilMs }

                LaunchedEffect(status) {
                    if (status is ProjectionStatus.Casting || status is ProjectionStatus.Idle) {
                        pairedListState.value = trustStore.getAll()
                        pinPromptError.value = null
                    }
                    if (status is ProjectionStatus.Error) {
                        val err = status as ProjectionStatus.Error
                        if (err.needsPairing) {
                            val last = lastAttemptedTarget
                            if (last != null) {
                                // Clear stale trust entry so card switches to "Tap to pair with PIN"
                                discovered.firstOrNull {
                                    it.address == last.host && it.tcpPort == last.port
                                }?.let { d ->
                                    trustStore.findByFingerprintPrefix(d.fpPrefix)?.let {
                                        trustStore.remove(it.fingerprint)
                                    }
                                }
                                pairedListState.value = trustStore.getAll()
                                pinPromptError.value = err.message
                                pinPromptTarget.value = last.copy(pin = null)
                                CastState.update(ProjectionStatus.Idle)
                            } else {
                                snackbarMessage.value = err.message
                            }
                        }
                    }
                }

                NothingCastScreen(
                    status = status,
                    discovered = discovered,
                    paired = paired,
                    settings = settings,
                    snackbarMessage = snack,
                    onConsumeSnackbar = { snackbarMessage.value = null },
                    onRefresh = { discovery.refreshNow() },
                    onScanQr = { launchQrScanner() },
                    onConnectDiscovered = { host ->
                        val isPaired = host.fpPrefix.isNotBlank() &&
                            trustStore.findByFingerprintPrefix(host.fpPrefix) != null
                        if (isPaired) {
                            beginProjection(host.address, host.tcpPort, host.name, host.hostId, null)
                        } else {
                            pinPromptTarget.value = PendingTarget(
                                host.address, host.tcpPort, host.name, host.hostId, null
                            )
                        }
                    },
                    onConnectPaired = { p ->
                        val live = discovered.firstOrNull {
                            it.fpPrefix.isNotBlank() && p.fingerprint.startsWith(it.fpPrefix)
                        }
                        beginProjection(
                            live?.address ?: p.lastHost,
                            live?.tcpPort ?: p.lastPort,
                            live?.name ?: p.name,
                            live?.hostId ?: p.hostId,
                            null
                        )
                    },
                    onForgetPaired = { p ->
                        trustStore.remove(p.fingerprint)
                        pairedListState.value = trustStore.getAll()
                        snackbarMessage.value = "Removed ${p.name}"
                    },
                    onManualPair = { ip, port, pin ->
                        beginProjection(ip, port, ip, ip, pin.ifBlank { null })
                    },
                    onStop = { ProjectionService.stop(this) },
                    onUpdateSettings = { s ->
                        settingsState.value = s
                        CastSettings.save(this, s)
                    },
                    pinTarget = pinTarget,
                    pinError = pinErr,
                    pinLockoutUntilMs = pinLockUntil,
                    onDismissPin = {
                        pinPromptTarget.value = null
                        pinPromptError.value = null
                    },
                    onSubmitPin = { t, pin ->
                        validatePinThenCast(t, pin)
                    }
                )
            }
        }
    }

    override fun onStart() {
        super.onStart()
        discovery.start()
        pairedListState.value = trustStore.getAll()
    }

    override fun onStop() {
        discovery.stop()
        super.onStop()
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        handleDeepLink(intent)
    }

    private fun handleDeepLink(intent: Intent?) {
        if (intent?.action == ACTION_QUICK_CAST) {
            val host = intent.getStringExtra(ProjectionService.EXTRA_HOST) ?: return
            val port = intent.getIntExtra(ProjectionService.EXTRA_PORT, Protocol.DEFAULT_TCP_PORT)
            val name = intent.getStringExtra(ProjectionService.EXTRA_NAME) ?: host
            val hostId = intent.getStringExtra(ProjectionService.EXTRA_HOST_ID) ?: ""
            beginProjection(host, port, name, hostId, null)
            return
        }
        val raw = intent?.dataString ?: return
        val uri = Protocol.parsePairingUri(raw) ?: return
        if (uri.pin.isNotBlank()) {
            val t = PendingTarget(uri.host, uri.tcpPort, uri.name, uri.hostId, null)
            pinPromptTarget.value = t
            validatePinThenCast(t, uri.pin)
        } else {
            beginProjection(uri.host, uri.tcpPort, uri.name, uri.hostId, null)
        }
    }

    private fun launchQrScanner() {
        val scanner = GmsBarcodeScanning.getClient(this)
        scanner.startScan()
            .addOnSuccessListener { barcode ->
                val raw = barcode.rawValue ?: return@addOnSuccessListener
                val uri = Protocol.parsePairingUri(raw)
                if (uri != null) {
                    if (uri.pin.isNotBlank()) {
                        val t = PendingTarget(uri.host, uri.tcpPort, uri.name, uri.hostId, null)
                        pinPromptTarget.value = t
                        validatePinThenCast(t, uri.pin)
                    } else {
                        beginProjection(uri.host, uri.tcpPort, uri.name, uri.hostId, null)
                    }
                } else {
                    snackbarMessage.value = "Invalid NothingCast QR code"
                }
            }
            .addOnFailureListener {
                snackbarMessage.value = "Use the 6-digit PIN option if QR scanner is unavailable"
            }
    }

    private fun validatePinThenCast(target: PendingTarget, pin: String) {
        if (System.currentTimeMillis() < pinLockoutUntilMs.value) return
        pinPromptError.value = "Checking PIN…"
        Thread({
            val s = com.nothingcast.app.net.CastSession(
                host = target.host,
                tcpPort = target.port,
                trustStore = trustStore,
                onKeyframeRequested = {},
                onRemoteStop = {}
            )
            val res = s.verifyAndPairOnly(target.name, target.hostId, pin)
            runOnUiThread {
                when (res) {
                    is com.nothingcast.app.net.CastSession.ConnectResult.Ready -> {
                        pairedListState.value = trustStore.getAll()
                        pinPromptTarget.value = null
                        pinPromptError.value = null
                        pinLockoutUntilMs.value = 0L
                        // Already paired & verified — now ask Android for "Start now" once!
                        beginProjection(target.host, target.port, target.name, target.hostId, null)
                    }
                    is com.nothingcast.app.net.CastSession.ConnectResult.Failed -> {
                        if (res.lockoutSec > 0) {
                            pinLockoutUntilMs.value = System.currentTimeMillis() + res.lockoutSec * 1000L
                            pinPromptError.value = "Too many wrong PINs"
                        } else {
                            pinPromptError.value = res.reason
                        }
                    }
                }
            }
        }, "NC-VerifyPin").apply { isDaemon = true; start() }
    }

    private fun beginProjection(host: String, port: Int, name: String, hostId: String, pin: String?) {
        pendingTarget = PendingTarget(host, port, name, hostId, pin)
        val needed = mutableListOf<String>()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
            ContextCompat.checkSelfPermission(this, Manifest.permission.POST_NOTIFICATIONS)
            != PackageManager.PERMISSION_GRANTED
        ) {
            needed.add(Manifest.permission.POST_NOTIFICATIONS)
        }
        if (settingsState.value.includeAudio &&
            ContextCompat.checkSelfPermission(this, Manifest.permission.RECORD_AUDIO)
            != PackageManager.PERMISSION_GRANTED
        ) {
            needed.add(Manifest.permission.RECORD_AUDIO)
        }
        if (needed.isNotEmpty()) {
            permissionsLauncher.launch(needed.toTypedArray())
        } else {
            launchScreenCapturePrompt()
        }
    }

    private fun launchScreenCapturePrompt() {
        val mpm = getSystemService(MediaProjectionManager::class.java)
        val intent = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            mpm.createScreenCaptureIntent(MediaProjectionConfig.createConfigForDefaultDisplay())
        } else {
            mpm.createScreenCaptureIntent()
        }
        mediaProjectionLauncher.launch(intent)
    }

    companion object {
        const val ACTION_QUICK_CAST = "com.nothingcast.app.QUICK_CAST"
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun NothingCastScreen(
    status: ProjectionStatus,
    discovered: List<DiscoveredHost>,
    paired: List<PairedLaptop>,
    settings: CastSettings,
    snackbarMessage: String?,
    onConsumeSnackbar: () -> Unit,
    onRefresh: () -> Unit,
    onScanQr: () -> Unit,
    onConnectDiscovered: (DiscoveredHost) -> Unit,
    onConnectPaired: (PairedLaptop) -> Unit,
    onForgetPaired: (PairedLaptop) -> Unit,
    onManualPair: (String, Int, String) -> Unit,
    onStop: () -> Unit,
    onUpdateSettings: (CastSettings) -> Unit,
    pinTarget: PendingTarget?,
    pinError: String?,
    pinLockoutUntilMs: Long,
    onDismissPin: () -> Unit,
    onSubmitPin: (PendingTarget, String) -> Unit
) {
    val snackHost = remember { SnackbarHostState() }
    var showSettings by remember { mutableStateOf(false) }
    var showManualDialog by remember { mutableStateOf(false) }

    LaunchedEffect(snackbarMessage) {
        if (snackbarMessage != null) {
            snackHost.showSnackbar(snackbarMessage)
            onConsumeSnackbar()
        }
    }

    Scaffold(
        containerColor = MaterialTheme.colorScheme.background,
        snackbarHost = { SnackbarHost(snackHost) },
        topBar = {
            TopAppBar(
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.background,
                    scrolledContainerColor = MaterialTheme.colorScheme.surfaceContainerLow
                ),
                title = {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Icon(
                            imageVector = Icons.Rounded.Cast,
                            contentDescription = null,
                            tint = MaterialTheme.colorScheme.primary,
                            modifier = Modifier.size(26.dp)
                        )
                        Spacer(Modifier.width(10.dp))
                        Text("NothingCast", fontWeight = FontWeight.SemiBold)
                    }
                },
                actions = {
                    IconButton(onClick = onRefresh) {
                        Icon(Icons.Rounded.Refresh, contentDescription = "Scan network")
                    }
                    IconButton(onClick = { showSettings = true }) {
                        Icon(Icons.Outlined.Settings, contentDescription = "Settings")
                    }
                }
            )
        }
    ) { padding ->
        // Avoid duplicating paired laptops that are already visible under Nearby laptops
        val offlinePaired = paired.filter { p ->
            discovered.none { d -> d.fpPrefix.isNotBlank() && p.fingerprint.startsWith(d.fpPrefix) }
        }
        LazyColumn(
            modifier = Modifier
                .fillMaxSize()
                .padding(padding)
                .padding(horizontal = 16.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
            contentPadding = PaddingValues(top = 4.dp, bottom = 32.dp)
        ) {
            // Hero Status Card (no blinking on stat updates!)
            item {
                HeroCastCard(status = status, settings = settings, onStop = onStop)
            }

            // Primary action: Scan QR (+ subtle Connect by IP action)
            item {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    FilledTonalButton(
                        onClick = onScanQr,
                        modifier = Modifier.weight(1f).height(48.dp),
                        shape = RoundedCornerShape(16.dp)
                    ) {
                        Icon(Icons.Rounded.QrCodeScanner, null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(8.dp))
                        Text("Pair with QR")
                    }
                    TextButton(
                        onClick = { showManualDialog = true },
                        modifier = Modifier.height(48.dp),
                        shape = RoundedCornerShape(16.dp)
                    ) {
                        Text("Enter IP")
                    }
                }
            }

            // Nearby Devices Section
            item {
                Row(
                    modifier = Modifier.fillMaxWidth().padding(top = 8.dp, start = 4.dp, end = 4.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween
                ) {
                    Text(
                        "Nearby laptops",
                        style = MaterialTheme.typography.titleSmall,
                        color = MaterialTheme.colorScheme.primary
                    )
                    if (discovered.isEmpty()) {
                        CircularProgressIndicator(
                            modifier = Modifier.size(14.dp),
                            strokeWidth = 2.dp,
                            color = MaterialTheme.colorScheme.primary
                        )
                    }
                }
            }

            if (discovered.isEmpty()) {
                item {
                    ElevatedCard(
                        modifier = Modifier.fillMaxWidth(),
                        shape = RoundedCornerShape(24.dp),
                        colors = CardDefaults.elevatedCardColors(
                            containerColor = MaterialTheme.colorScheme.surfaceContainerLow
                        )
                    ) {
                        Row(
                            modifier = Modifier.padding(20.dp),
                            verticalAlignment = Alignment.CenterVertically
                        ) {
                            Icon(
                                Icons.Outlined.LaptopWindows,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                                modifier = Modifier.size(32.dp)
                            )
                            Spacer(Modifier.width(16.dp))
                            Column {
                                Text(
                                    "Looking for NothingCast on Windows",
                                    style = MaterialTheme.typography.titleMedium
                                )
                                Text(
                                    "Open NothingCast Receiver on your laptop connected to the same Wi-Fi or hotspot.",
                                    style = MaterialTheme.typography.bodyMedium,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                            }
                        }
                    }
                }
            } else {
                items(discovered, key = { it.hostId }) { host ->
                    val matchedPaired = if (host.fpPrefix.isNotBlank()) {
                        paired.firstOrNull { it.fingerprint.startsWith(host.fpPrefix) }
                    } else null
                    val isPaired = matchedPaired != null
                    DeviceCard(
                        name = host.name,
                        subtitle = "${host.address} • ${if (isPaired) "Paired • Tap to cast" else "Tap to pair with PIN"}",
                        isPaired = isPaired,
                        onClick = { onConnectDiscovered(host) },
                        onForget = if (matchedPaired != null) { { onForgetPaired(matchedPaired) } } else null
                    )
                }
            }

            // Saved offline devices (only shown when not already listed under Nearby laptops)
            if (offlinePaired.isNotEmpty()) {
                item {
                    Text(
                        "Saved laptops",
                        style = MaterialTheme.typography.titleSmall,
                        color = MaterialTheme.colorScheme.primary,
                        modifier = Modifier.padding(top = 12.dp, start = 4.dp)
                    )
                }
                items(offlinePaired, key = { it.fingerprint }) { p ->
                    PairedDeviceCard(
                        laptop = p,
                        onCast = { onConnectPaired(p) },
                        onForget = { onForgetPaired(p) }
                    )
                }
            }
        }
    }

    if (showSettings) {
        SettingsBottomSheet(
            settings = settings,
            onDismiss = { showSettings = false },
            onSave = {
                onUpdateSettings(it)
                showSettings = false
            }
        )
    }

    if (showManualDialog) {
        ManualPairDialog(
            onDismiss = { showManualDialog = false },
            onConnect = { ip, port, pin ->
                showManualDialog = false
                onManualPair(ip, port, pin)
            }
        )
    }

    if (pinTarget != null) {
        PinPairDialog(
            target = pinTarget,
            errorText = pinError,
            lockoutUntilMs = pinLockoutUntilMs,
            onDismiss = onDismissPin,
            onSubmit = { pin -> onSubmitPin(pinTarget, pin) }
        )
    }
}

@Composable
private fun PinPairDialog(
    target: PendingTarget,
    errorText: String?,
    lockoutUntilMs: Long,
    onDismiss: () -> Unit,
    onSubmit: (String) -> Unit
) {
    var pin by remember { mutableStateOf("") }
    var remainingSec by remember { mutableStateOf(0) }

    LaunchedEffect(lockoutUntilMs) {
        while (true) {
            val remMs = lockoutUntilMs - System.currentTimeMillis()
            if (remMs > 0) {
                remainingSec = ((remMs + 999L) / 1000L).toInt()
                kotlinx.coroutines.delay(250L)
            } else {
                remainingSec = 0
                break
            }
        }
    }

    LaunchedEffect(errorText, remainingSec) {
        if ((!errorText.isNullOrBlank() && !errorText.startsWith("Checking")) || remainingSec > 0) {
            pin = ""
        }
    }

    val isLocked = remainingSec > 0
    val isChecking = errorText?.startsWith("Checking") == true

    AlertDialog(
        onDismissRequest = onDismiss,
        icon = {
            Icon(
                if (isLocked) Icons.Rounded.LockClock else Icons.Rounded.VerifiedUser,
                null,
                tint = if (isLocked) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.primary
            )
        },
        title = { Text(if (isLocked) "Pairing locked" else "Pair with ${target.name}") },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(12.dp)) {
                if (isLocked) {
                    Text(
                        "Too many wrong PINs. Try again in ${remainingSec}s.",
                        style = MaterialTheme.typography.bodyMedium,
                        color = MaterialTheme.colorScheme.error
                    )
                } else if (!errorText.isNullOrBlank()) {
                    Text(
                        errorText,
                        style = MaterialTheme.typography.bodyMedium,
                        color = if (isChecking) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.error
                    )
                }
                Text(
                    if (isLocked) "A new PIN and QR code are now shown on your laptop."
                    else "Enter the 6-digit pairing PIN shown on NothingCast Receiver to verify the E2E encryption keys.",
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
                OutlinedTextField(
                    value = pin,
                    onValueChange = { if (!isLocked && it.length <= 6) pin = it.filter(Char::isDigit) },
                    label = { Text("6-digit PIN") },
                    enabled = !isLocked && !isChecking,
                    isError = isLocked || (!errorText.isNullOrBlank() && !isChecking),
                    singleLine = true,
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                    textStyle = LocalTextStyle.current.copy(
                        fontFamily = FontFamily.Monospace,
                        fontWeight = FontWeight.SemiBold
                    ),
                    modifier = Modifier.fillMaxWidth()
                )
            }
        },
        confirmButton = {
            Button(
                onClick = { onSubmit(pin) },
                enabled = !isLocked && !isChecking && pin.length == 6
            ) {
                Text(if (isLocked) "Wait ${remainingSec}s" else "Pair & Cast")
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("Cancel") }
        }
    )
}

@Composable
private fun HeroCastCard(
    status: ProjectionStatus,
    settings: CastSettings,
    onStop: () -> Unit
) {
    val targetBg by animateColorAsState(
        when (status) {
            is ProjectionStatus.Casting -> MaterialTheme.colorScheme.primaryContainer
            is ProjectionStatus.Error -> MaterialTheme.colorScheme.errorContainer
            else -> MaterialTheme.colorScheme.surfaceContainerLow
        },
        label = "heroBg"
    )

    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(28.dp),
        color = targetBg,
        contentColor = when (status) {
            is ProjectionStatus.Casting -> MaterialTheme.colorScheme.onPrimaryContainer
            is ProjectionStatus.Error -> MaterialTheme.colorScheme.onErrorContainer
            else -> MaterialTheme.colorScheme.onSurface
        },
        tonalElevation = if (status is ProjectionStatus.Idle) 1.dp else 0.dp
    ) {
        AnimatedContent(
            targetState = status,
            contentKey = { it::class }, // prevents blinking when fps/bitrate update every second!
            label = "heroState"
        ) { st ->
            when (st) {
                is ProjectionStatus.Idle -> {
                    Column(modifier = Modifier.padding(24.dp)) {
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Box(
                                modifier = Modifier
                                    .size(48.dp)
                                    .clip(CircleShape)
                                    .background(MaterialTheme.colorScheme.primary.copy(alpha = 0.12f)),
                                contentAlignment = Alignment.Center
                            ) {
                                Icon(
                                    Icons.Rounded.CastConnected,
                                    contentDescription = null,
                                    tint = MaterialTheme.colorScheme.primary
                                )
                            }
                            Spacer(Modifier.width(16.dp))
                            Column {
                                Text("Ready to project", style = MaterialTheme.typography.titleLarge)
                                Text(
                                    "${settings.resolution.label} • ${settings.fps} fps • ${settings.bitrateMbps} Mbps • ${if (settings.includeAudio) settings.audioCodec.name else "Muted"}",
                                    style = MaterialTheme.typography.bodyMedium,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                            }
                        }
                    }
                }

                is ProjectionStatus.Connecting -> {
                    Row(
                        modifier = Modifier.padding(24.dp),
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        CircularProgressIndicator(modifier = Modifier.size(32.dp), strokeWidth = 3.dp)
                        Spacer(Modifier.width(16.dp))
                        Column {
                            Text("Connecting securely…", style = MaterialTheme.typography.titleMedium)
                            Text(
                                "Verifying E2E keys with ${st.targetName}",
                                style = MaterialTheme.typography.bodyMedium,
                                color = MaterialTheme.colorScheme.onSurfaceVariant
                            )
                        }
                    }
                }

                is ProjectionStatus.Casting -> {
                    Column(modifier = Modifier.padding(24.dp)) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.SpaceBetween
                        ) {
                            Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.weight(1f)) {
                                Box(
                                    modifier = Modifier
                                        .size(12.dp)
                                        .clip(CircleShape)
                                        .background(MaterialTheme.colorScheme.primary)
                                )
                                Spacer(Modifier.width(10.dp))
                                Column {
                                    Text(
                                        "Projecting to ${st.targetName}",
                                        style = MaterialTheme.typography.titleMedium,
                                        color = MaterialTheme.colorScheme.onPrimaryContainer,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis
                                    )
                                    Text(
                                        "End-to-end encrypted",
                                        style = MaterialTheme.typography.labelSmall,
                                        color = MaterialTheme.colorScheme.onPrimaryContainer.copy(alpha = 0.78f)
                                    )
                                }
                            }
                            FilledTonalButton(
                                onClick = onStop,
                                colors = ButtonDefaults.filledTonalButtonColors(
                                    containerColor = MaterialTheme.colorScheme.error,
                                    contentColor = MaterialTheme.colorScheme.onError
                                ),
                                shape = RoundedCornerShape(50)
                            ) {
                                Icon(Icons.Rounded.Stop, null, modifier = Modifier.size(18.dp))
                                Spacer(Modifier.width(4.dp))
                                Text("Stop")
                            }
                        }

                        Spacer(Modifier.height(16.dp))
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(8.dp)
                        ) {
                            StatChip("${st.width}×${st.height}", Modifier.weight(1.1f))
                            StatChip("${st.fps} fps", Modifier.weight(0.75f))
                            StatChip(String.format("%.1f Mbps", st.bitrateKbps / 1000f), Modifier.weight(1f))
                        }
                    }
                }

                is ProjectionStatus.Error -> {
                    Row(
                        modifier = Modifier.padding(20.dp),
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        Icon(
                            Icons.Rounded.ErrorOutline,
                            contentDescription = null,
                            tint = MaterialTheme.colorScheme.error
                        )
                        Spacer(Modifier.width(12.dp))
                        Column(modifier = Modifier.weight(1f)) {
                            Text(
                                "Connection issue",
                                style = MaterialTheme.typography.titleMedium,
                                color = MaterialTheme.colorScheme.onErrorContainer
                            )
                            Text(
                                st.message,
                                style = MaterialTheme.typography.bodyMedium,
                                color = MaterialTheme.colorScheme.onErrorContainer.copy(alpha = 0.85f)
                            )
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun StatChip(label: String, modifier: Modifier = Modifier) {
    Surface(
        modifier = modifier,
        shape = RoundedCornerShape(12.dp),
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        contentColor = MaterialTheme.colorScheme.onSurface
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.labelMedium,
            color = MaterialTheme.colorScheme.onSurface,
            modifier = Modifier.padding(vertical = 8.dp, horizontal = 8.dp),
            maxLines = 1
        )
    }
}

@Composable
private fun DeviceCard(
    name: String,
    subtitle: String,
    isPaired: Boolean,
    onClick: () -> Unit,
    onForget: (() -> Unit)? = null
) {
    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(22.dp))
            .clickable(onClick = onClick),
        shape = RoundedCornerShape(22.dp),
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        tonalElevation = 1.dp
    ) {
        Row(
            modifier = Modifier.padding(start = 16.dp, top = 14.dp, bottom = 14.dp, end = 12.dp),
            verticalAlignment = Alignment.CenterVertically
        ) {
            Box(
                modifier = Modifier
                    .size(44.dp)
                    .clip(RoundedCornerShape(14.dp))
                    .background(
                        if (isPaired) MaterialTheme.colorScheme.primaryContainer
                        else MaterialTheme.colorScheme.surfaceContainerHigh
                    ),
                contentAlignment = Alignment.Center
            ) {
                Icon(
                    imageVector = Icons.Outlined.LaptopWindows,
                    contentDescription = null,
                    tint = if (isPaired) MaterialTheme.colorScheme.onPrimaryContainer
                    else MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
            Spacer(Modifier.width(14.dp))
            Column(modifier = Modifier.weight(1f)) {
                Text(name, style = MaterialTheme.typography.titleMedium, maxLines = 1, overflow = TextOverflow.Ellipsis)
                Text(
                    subtitle,
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis
                )
            }
            if (onForget != null) {
                IconButton(onClick = onForget) {
                    Icon(
                        imageVector = Icons.Outlined.DeleteOutline,
                        contentDescription = "Forget laptop",
                        tint = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
            }
            Icon(
                imageVector = if (isPaired) Icons.Rounded.Cast else Icons.Rounded.LockOpen,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.primary
            )
        }
    }
}

@Composable
private fun PairedDeviceCard(
    laptop: PairedLaptop,
    onCast: () -> Unit,
    onForget: () -> Unit
) {
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(22.dp),
        color = MaterialTheme.colorScheme.surfaceContainerLow
    ) {
        Row(
            modifier = Modifier
                .clickable(onClick = onCast)
                .padding(start = 16.dp, top = 12.dp, bottom = 12.dp, end = 8.dp),
            verticalAlignment = Alignment.CenterVertically
        ) {
            Icon(
                Icons.Rounded.Lock,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.primary,
                modifier = Modifier.size(20.dp)
            )
            Spacer(Modifier.width(14.dp))
            Column(modifier = Modifier.weight(1f)) {
                Text(laptop.name, style = MaterialTheme.typography.titleMedium, maxLines = 1)
                Text(
                    "Key ${laptop.shortFingerprint}",
                    style = MaterialTheme.typography.labelSmall,
                    fontFamily = FontFamily.Monospace,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
            IconButton(onClick = onForget) {
                Icon(
                    Icons.Outlined.DeleteOutline,
                    contentDescription = "Forget device",
                    tint = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
        }
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun SettingsBottomSheet(
    settings: CastSettings,
    onDismiss: () -> Unit,
    onSave: (CastSettings) -> Unit
) {
    var draft by remember { mutableStateOf(settings) }
    ModalBottomSheet(onDismissRequest = onDismiss) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 24.dp)
                .padding(bottom = 32.dp),
            verticalArrangement = Arrangement.spacedBy(16.dp)
        ) {
            Text("Projection settings", style = MaterialTheme.typography.headlineSmall)

            Text("Resolution", style = MaterialTheme.typography.labelMedium, color = MaterialTheme.colorScheme.primary)
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                ResolutionPreset.entries.forEach { preset ->
                    FilterChip(
                        selected = draft.resolution == preset,
                        onClick = { draft = draft.copy(resolution = preset) },
                        label = { Text(preset.label) }
                    )
                }
            }

            Text("Frame rate", style = MaterialTheme.typography.labelMedium, color = MaterialTheme.colorScheme.primary)
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                listOf(30, 60).forEach { fps ->
                    FilterChip(
                        selected = draft.fps == fps,
                        onClick = { draft = draft.copy(fps = fps) },
                        label = { Text("$fps fps") }
                    )
                }
            }

            Column {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween
                ) {
                    Text("Video bitrate", style = MaterialTheme.typography.labelMedium, color = MaterialTheme.colorScheme.primary)
                    Text("${draft.bitrateMbps} Mbps", style = MaterialTheme.typography.labelMedium)
                }
                Slider(
                    value = draft.bitrateMbps.toFloat(),
                    onValueChange = { draft = draft.copy(bitrateMbps = it.toInt()) },
                    valueRange = 3f..20f,
                    steps = 16
                )
            }

            Text("Smoothness buffer (A/V sync)", style = MaterialTheme.typography.labelMedium, color = MaterialTheme.colorScheme.primary)
            Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                listOf(400 to "0.4s", 750 to "0.75s", 1500 to "1.5s", 2000 to "2s").forEach { (ms, label) ->
                    FilterChip(
                        selected = draft.bufferMs == ms,
                        onClick = { draft = draft.copy(bufferMs = ms) },
                        label = { Text(label) }
                    )
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween
            ) {
                Column {
                    Text("Project device audio", style = MaterialTheme.typography.titleMedium)
                    Text(
                        "Streams app audio alongside video",
                        style = MaterialTheme.typography.bodyMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
                Switch(
                    checked = draft.includeAudio,
                    onCheckedChange = { draft = draft.copy(includeAudio = it) }
                )
            }

            if (draft.includeAudio) {
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    AudioCodecOption.entries.forEach { opt ->
                        FilterChip(
                            selected = draft.audioCodec == opt,
                            onClick = { draft = draft.copy(audioCodec = opt) },
                            label = { Text(opt.name) }
                        )
                    }
                }
            }

            Button(
                onClick = { onSave(draft) },
                modifier = Modifier.fillMaxWidth().height(50.dp),
                shape = RoundedCornerShape(16.dp)
            ) {
                Text("Save settings")
            }
        }
    }
}

@Composable
private fun ManualPairDialog(
    onDismiss: () -> Unit,
    onConnect: (String, Int, String) -> Unit
) {
    var ip by remember { mutableStateOf("") }
    var port by remember { mutableStateOf(Protocol.DEFAULT_TCP_PORT.toString()) }
    var pin by remember { mutableStateOf("") }

    AlertDialog(
        onDismissRequest = onDismiss,
        icon = { Icon(Icons.Rounded.LaptopWindows, null) },
        title = { Text("Pair manually") },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                OutlinedTextField(
                    value = ip,
                    onValueChange = { ip = it.trim() },
                    label = { Text("Laptop IP address") },
                    placeholder = { Text("10.101.223.70") },
                    singleLine = true
                )
                OutlinedTextField(
                    value = port,
                    onValueChange = { port = it.filter(Char::isDigit) },
                    label = { Text("Port") },
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                    singleLine = true
                )
                OutlinedTextField(
                    value = pin,
                    onValueChange = { if (it.length <= 6) pin = it.filter(Char::isDigit) },
                    label = { Text("6-digit PIN (first time)") },
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                    singleLine = true
                )
            }
        },
        confirmButton = {
            Button(
                onClick = { onConnect(ip, port.toIntOrNull() ?: Protocol.DEFAULT_TCP_PORT, pin) },
                enabled = ip.isNotBlank()
            ) { Text("Connect") }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("Cancel") }
        }
    )
}
