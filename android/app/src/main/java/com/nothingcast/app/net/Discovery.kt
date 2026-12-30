package com.nothingcast.app.net

import android.content.Context
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.net.wifi.WifiManager
import android.util.Log
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import org.json.JSONObject
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.Inet4Address
import java.net.InetAddress
import java.net.NetworkInterface
import java.util.concurrent.ConcurrentHashMap

data class DiscoveredHost(
    val hostId: String,
    val name: String,
    val address: String,
    val tcpPort: Int,
    val udpPort: Int,
    val fpPrefix: String,
    val lastSeenMs: Long,
    val source: String
)

/**
 * Dual discovery engine:
 * 1) UDP broadcast beacon (port 47819) — works reliably on BOTH regular Wi-Fi (wlan0) AND
 *    Android Hotspot (ap0) where mDNS multicast may not cross interfaces.
 * 2) Android NsdManager (_nothingcast._tcp.) — Google-standard mDNS discovery.
 */
class Discovery(private val context: Context, private val scope: CoroutineScope) {
    private val _hosts = MutableStateFlow<List<DiscoveredHost>>(emptyList())
    val hosts: StateFlow<List<DiscoveredHost>> = _hosts.asStateFlow()

    private val seen = ConcurrentHashMap<String, DiscoveredHost>()
    private var udpJob: Job? = null
    private var pruneJob: Job? = null
    private var udpSocket: DatagramSocket? = null
    private var nsdManager: NsdManager? = null
    private var discoveryListener: NsdManager.DiscoveryListener? = null
    private var multicastLock: WifiManager.MulticastLock? = null

    fun start() {
        stop()
        val wm = context.applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
        multicastLock = wm?.createMulticastLock("nothingcast_mdns")?.apply {
            setReferenceCounted(false)
            runCatching { acquire() }
        }
        startUdpDiscovery()
        startMdnsDiscovery()
        pruneJob = scope.launch(Dispatchers.Default) {
            while (isActive) {
                delay(2500)
                val cutoff = System.currentTimeMillis() - 9000
                var changed = false
                val it = seen.entries.iterator()
                while (it.hasNext()) {
                    if (it.next().value.lastSeenMs < cutoff) {
                        it.remove()
                        changed = true
                    }
                }
                if (changed) emitHosts()
                sendBroadcastProbe()
            }
        }
    }

    fun refreshNow() {
        scope.launch(Dispatchers.IO) { sendBroadcastProbe() }
    }

    fun stop() {
        pruneJob?.cancel()
        pruneJob = null
        udpJob?.cancel()
        udpJob = null
        runCatching { udpSocket?.close() }
        udpSocket = null
        stopMdnsDiscovery()
        runCatching { multicastLock?.release() }
        multicastLock = null
    }

    private fun startUdpDiscovery() {
        udpJob = scope.launch(Dispatchers.IO) {
            try {
                val sock = DatagramSocket(null).apply {
                    reuseAddress = true
                    broadcast = true
                    soTimeout = 1500
                    bind(java.net.InetSocketAddress(Protocol.DISCOVERY_PORT))
                }
                udpSocket = sock
                sendBroadcastProbe()
                val buf = ByteArray(2048)
                while (isActive) {
                    val pkt = DatagramPacket(buf, buf.size)
                    try {
                        sock.receive(pkt)
                        val msg = String(pkt.data, pkt.offset, pkt.length, Charsets.UTF_8)
                        if (msg.startsWith("{")) {
                            handleBeaconJson(msg, pkt.address.hostAddress ?: continue, "Local")
                        }
                    } catch (_: java.net.SocketTimeoutException) {
                        // expected
                    }
                }
            } catch (e: Exception) {
                Log.w(TAG, "UDP discovery error: ${e.message}")
            }
        }
    }

    private fun sendBroadcastProbe() {
        val payload = "NC_DISCOVER".toByteArray(Charsets.UTF_8)
        val targets = linkedSetOf("255.255.255.255")
        try {
            val ifaces = NetworkInterface.getNetworkInterfaces() ?: return
            while (ifaces.hasMoreElements()) {
                val ni = ifaces.nextElement()
                if (!ni.isUp || ni.isLoopback) continue
                for (ia in ni.interfaceAddresses) {
                    val bcast = ia.broadcast
                    if (bcast is Inet4Address) {
                        bcast.hostAddress?.let { targets.add(it) }
                    }
                }
            }
        } catch (_: Exception) {
        }

        val sock = udpSocket ?: return
        for (addr in targets) {
            try {
                val target = InetAddress.getByName(addr)
                sock.send(DatagramPacket(payload, payload.size, target, Protocol.DISCOVERY_PORT))
            } catch (_: Exception) {
            }
        }
    }

    private fun handleBeaconJson(jsonStr: String, senderIp: String, source: String) {
        try {
            val o = JSONObject(jsonStr)
            if (o.optString("magic") != "NC1") return
            val hostId = o.optString("hostId", senderIp)
            val name = o.optString("name", "Windows PC")
            val tcpPort = o.optInt("tcpPort", Protocol.DEFAULT_TCP_PORT)
            val udpPort = o.optInt("udpPort", Protocol.DEFAULT_UDP_PORT)
            val fp = o.optString("fp", "").lowercase()
            seen[hostId] = DiscoveredHost(
                hostId = hostId,
                name = name,
                address = senderIp,
                tcpPort = tcpPort,
                udpPort = udpPort,
                fpPrefix = fp,
                lastSeenMs = System.currentTimeMillis(),
                source = source
            )
            emitHosts()
        } catch (_: Exception) {
        }
    }

    private fun startMdnsDiscovery() {
        try {
            val mgr = context.getSystemService(Context.NSD_SERVICE) as NsdManager
            nsdManager = mgr
            val listener = object : NsdManager.DiscoveryListener {
                override fun onDiscoveryStarted(regType: String) {}
                override fun onServiceFound(service: NsdServiceInfo) {
                    if (!service.serviceType.contains("nothingcast")) return
                    @Suppress("DEPRECATION")
                    mgr.resolveService(service, object : NsdManager.ResolveListener {
                        override fun onResolveFailed(info: NsdServiceInfo, errorCode: Int) {}
                        override fun onServiceResolved(info: NsdServiceInfo) {
                            val ip = info.host?.hostAddress ?: return
                            val fp = info.attributes["fp"]?.toString(Charsets.UTF_8) ?: ""
                            val hostId = info.attributes["id"]?.toString(Charsets.UTF_8) ?: ip
                            val name = info.serviceName.ifBlank { "Windows PC" }
                            seen[hostId] = DiscoveredHost(
                                hostId = hostId,
                                name = name,
                                address = ip,
                                tcpPort = info.port,
                                udpPort = Protocol.DEFAULT_UDP_PORT,
                                fpPrefix = fp.lowercase(),
                                lastSeenMs = System.currentTimeMillis(),
                                source = "mDNS"
                            )
                            emitHosts()
                        }
                    })
                }
                override fun onServiceLost(service: NsdServiceInfo) {}
                override fun onDiscoveryStopped(serviceType: String) {}
                override fun onStartDiscoveryFailed(serviceType: String, errorCode: Int) {}
                override fun onStopDiscoveryFailed(serviceType: String, errorCode: Int) {}
            }
            discoveryListener = listener
            mgr.discoverServices(Protocol.MDNS_SERVICE_TYPE, NsdManager.PROTOCOL_DNS_SD, listener)
        } catch (e: Exception) {
            Log.w(TAG, "mDNS discovery unavailable: ${e.message}")
        }
    }

    private fun stopMdnsDiscovery() {
        val l = discoveryListener ?: return
        runCatching { nsdManager?.stopServiceDiscovery(l) }
        discoveryListener = null
    }

    private fun emitHosts() {
        _hosts.value = seen.values.sortedBy { it.name.lowercase() }
    }

    companion object {
        private const val TAG = "NothingCastDiscovery"
    }
}
