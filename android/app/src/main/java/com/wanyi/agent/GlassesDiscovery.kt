package com.wanyi.agent

import android.content.Context
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.util.Log
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import java.net.Inet4Address

/**
 * Finds the glasses on the local network: they advertise _wanyi._tcp
 * (platform/link/link_discovery.hpp). The core has no dns_sd on Android, so
 * the app browses with NsdManager and hands the address to the agent
 * (AgentSession.setGlassesTarget), as android/README.md describes. Runs while
 * the link is on with no fixed address.
 */
class GlassesDiscovery(context: Context, private val onFound: (host: String, port: Int) -> Unit) {
    private val nsd = context.getSystemService(NsdManager::class.java)
    private val handler = Handler(Looper.getMainLooper())
    private var browsing = false
    private var resolving = false

    /** The last glasses found ("name · host:port"), for the settings page. */
    var found by mutableStateOf<String?>(null)
        private set
    private var last: Pair<String, Int>? = null

    /** Hands the last address found to a restarted agent again. */
    fun replay() {
        last?.let { (host, port) -> if (browsing) onFound(host, port) }
    }

    fun start() {
        if (browsing || nsd == null) return
        browsing = true
        try {
            nsd.discoverServices(SERVICE_TYPE, NsdManager.PROTOCOL_DNS_SD, listener)
        } catch (e: Exception) {
            Log.w(TAG, "discoverServices failed", e)
            browsing = false
        }
    }

    fun stop() {
        if (!browsing) return
        browsing = false
        try {
            nsd?.stopServiceDiscovery(listener)
        } catch (_: Exception) {
        }
    }

    private val listener = object : NsdManager.DiscoveryListener {
        override fun onDiscoveryStarted(serviceType: String) = Unit
        override fun onDiscoveryStopped(serviceType: String) = Unit
        override fun onStartDiscoveryFailed(serviceType: String, errorCode: Int) {
            Log.w(TAG, "discovery failed $errorCode")
            handler.post { browsing = false }
        }
        override fun onStopDiscoveryFailed(serviceType: String, errorCode: Int) = Unit
        override fun onServiceLost(service: NsdServiceInfo) = Unit

        override fun onServiceFound(service: NsdServiceInfo) {
            handler.post { resolve(service) }
        }
    }

    @Suppress("DEPRECATION")  // resolveService: the callback API replacing it needs API 34
    private fun resolve(service: NsdServiceInfo) {
        if (resolving || !browsing) return
        resolving = true
        nsd?.resolveService(service, object : NsdManager.ResolveListener {
            override fun onResolveFailed(info: NsdServiceInfo, errorCode: Int) {
                handler.post { resolving = false }
            }

            override fun onServiceResolved(info: NsdServiceInfo) {
                val address = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                    info.hostAddresses.firstOrNull { it is Inet4Address } ?: info.hostAddresses.firstOrNull()
                } else {
                    info.host
                }
                val host = address?.hostAddress
                handler.post {
                    resolving = false
                    if (host == null || !browsing) return@post
                    found = "${info.serviceName} · $host:${info.port}"
                    last = host to info.port
                    onFound(host, info.port)
                }
            }
        })
    }

    private companion object {
        const val SERVICE_TYPE = "_wanyi._tcp"
        const val TAG = "WanyiDiscovery"
    }
}
