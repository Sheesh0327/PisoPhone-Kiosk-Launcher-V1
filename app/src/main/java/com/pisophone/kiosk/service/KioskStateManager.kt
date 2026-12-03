package com.pisophone.kiosk.service

import android.content.Context
import android.util.Log
import com.pisophone.kiosk.network.Esp32Responses
import com.pisophone.kiosk.security.KioskSecurity
import kotlinx.coroutines.flow.MutableStateFlow

/**
 * Single source of truth for the UI-visible kiosk state, exposed as StateFlows.
 *
 * `appState` follows the session state machine in [SessionRules] (0 locked, 1 armed-locked,
 * 2 unlocked, 3 unlocked-armed). Other classes change it only through
 * SessionRules transitions so the numbers never get computed ad hoc.
 */
class KioskStateManager(private val context: Context) {
    companion object {
        private const val TAG = "KioskStateManager"
        private const val PREFS_NAME = "kiosk_persistent_state"
        const val ESP32_WEB_PORT = 8055
    }

    val appState = MutableStateFlow(0) // 0: block, 1: wait, 2: unlocked, 3: unlocked+wait
    val sessionTimeRemaining = MutableStateFlow(0)
    val sessionExpiryDeadlineMs = MutableStateFlow(0L)
    val sessionRevision = MutableStateFlow(0L)
    val paymentTimeout = MutableStateFlow(0)
    val coinsInserted = MutableStateFlow(0)
    val themeIndex = MutableStateFlow(0)
    val deviceIp = MutableStateFlow("127.0.0.1")
    val deviceId = MutableStateFlow("")
    val isEsp32Online = MutableStateFlow(false)
    val esp32MacAddress = MutableStateFlow("")
    val armFailure = MutableStateFlow<Esp32Responses.ArmFailure?>(null)
    val isArmingInProgress = MutableStateFlow(false)
    val pricePerCoin = MutableStateFlow(1.0)
    val minutesPerCoin = MutableStateFlow(6)
    var esp32Ip: String? = null
    val isSlotExpired = MutableStateFlow(false)
    val slotExpiryMessage = MutableStateFlow("")
    val slotNumber = MutableStateFlow(0)
    val isArenaMode = MutableStateFlow(false)
    val arenaPlayerRole = MutableStateFlow(0) // 1: Player 1, 2: Player 2
    val arenaStakeMinutes = MutableStateFlow(15)
    val isArenaBannerVisible = MutableStateFlow(false)

    /** The card number of the player signed in on this phone (empty when none); persisted so a reboot keeps their session. */
    val signedInAccount = MutableStateFlow("")
    val signingOut = java.util.concurrent.atomic.AtomicBoolean(false)

    /** That player's display name (empty until they choose one). */
    val signedInName = MutableStateFlow("")

    init {
        deviceIp.value = getLocalIpAddress()
        initDeviceId()
    }

    private var networkCallback: android.net.ConnectivityManager.NetworkCallback? = null

    /** Re-reads the phone's IPv4 address; returns true if it changed. */
    fun refreshDeviceIp(): Boolean {
        val newIp = getLocalIpAddress()
        if (newIp != deviceIp.value) {
            Log.i(TAG, "Device IP changed: ${deviceIp.value} -> $newIp")
            deviceIp.value = newIp
            return true
        }
        return false
    }

    /**
     * The IP used to be read once at construction, so a DHCP renewal or Wi-Fi reconnect left
     * heartbeats / arm requests advertising a stale address. Track the default network instead.
     */
    @Synchronized
    fun startNetworkMonitoring(onIpChanged: (String) -> Unit = {}) {
        if (networkCallback != null) return
        val cm = context.getSystemService(Context.CONNECTIVITY_SERVICE) as? android.net.ConnectivityManager ?: return
        val callback = object : android.net.ConnectivityManager.NetworkCallback() {
            private fun update() {
                if (refreshDeviceIp()) {
                    try {
                        onIpChanged(deviceIp.value)
                    } catch (e: Exception) {
                        Log.w(TAG, "onIpChanged handler failed: ${e.message}")
                    }
                }
            }

            override fun onAvailable(network: android.net.Network) = update()
            override fun onLinkPropertiesChanged(network: android.net.Network, linkProperties: android.net.LinkProperties) = update()
            override fun onLost(network: android.net.Network) = update()
        }
        try {
            cm.registerDefaultNetworkCallback(callback)
            networkCallback = callback
            refreshDeviceIp()
        } catch (e: Exception) {
            Log.w(TAG, "Failed to register network callback: ${e.message}")
        }
    }

    @Synchronized
    fun stopNetworkMonitoring() {
        val callback = networkCallback ?: return
        networkCallback = null
        try {
            val cm = context.getSystemService(Context.CONNECTIVITY_SERVICE) as? android.net.ConnectivityManager
            cm?.unregisterNetworkCallback(callback)
        } catch (e: Exception) {
            Log.w(TAG, "Failed to unregister network callback: ${e.message}")
        }
    }

    private fun initDeviceId() {
        deviceId.value = com.pisophone.kiosk.security.KioskSecurity.getHardwareId(context)
    }

    @Synchronized
    fun applySessionUpdate(
        snapshot: com.pisophone.kiosk.repository.SessionSnapshot,
        targetAppState: Int? = null,
    ): Boolean {
        if (snapshot.revision < sessionRevision.value) {
            Log.d(TAG, "Ignoring stale session update: incoming rev ${snapshot.revision} < current rev ${sessionRevision.value}")
            return false
        }
        sessionRevision.value = snapshot.revision
        sessionExpiryDeadlineMs.value = snapshot.deadlineMs
        sessionTimeRemaining.value = snapshot.remainingSeconds
        if (targetAppState != null) {
            appState.value = targetAppState
        }
        return true
    }

    @Synchronized
    fun applySessionUpdate(
        deadlineMs: Long,
        remainingSeconds: Int,
        revision: Long,
        targetAppState: Int? = null,
    ): Boolean = applySessionUpdate(
        com.pisophone.kiosk.repository.SessionSnapshot(deadlineMs, remainingSeconds, revision),
        targetAppState,
    )

    fun saveState(txSet: Set<String> = emptySet()) {
        try {
            val deviceContext = context.createDeviceProtectedStorageContext()
            val prefs = deviceContext.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            prefs.edit()
                .putInt("app_state", appState.value)
                .putInt("coins_inserted", coinsInserted.value)
                .putFloat("price_per_coin", pricePerCoin.value.toFloat())
                .putInt("minutes_per_coin", minutesPerCoin.value)
                .putInt("target_port", ESP32_WEB_PORT)
                .putString("signed_in_account", signedInAccount.value)
                .putString("signed_in_name", signedInName.value)
                .putStringSet("processed_tx_ids", txSet.take(20).toSet())
                .apply()
        } catch (e: Exception) {
            Log.e(TAG, "Failed to persist state to SharedPreferences: ${e.message}")
        }
    }

    fun restoreState(): Set<String> = try {
        val deviceContext = context.createDeviceProtectedStorageContext()
        val prefs = deviceContext.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val savedState = prefs.getInt("app_state", 0)

        // Read authoritative paid balance through PaymentRepository
        val paymentRepo = com.pisophone.kiosk.repository.PaymentRepository(
            db = com.pisophone.kiosk.db.AppDatabase.getDatabase(context),
            context = context,
        )
        val restored = paymentRepo.restoreSessionState()

        pricePerCoin.value = prefs.getFloat("price_per_coin", 1.0f).toDouble()
        minutesPerCoin.value = prefs.getInt("minutes_per_coin", 6)
        esp32Ip = null

        val savedTxSet = prefs.getStringSet("processed_tx_ids", emptySet()) ?: emptySet()

        val effectiveRemainingSec = restored.remainingSeconds
        val effectiveDeadline = restored.deadlineMs
        sessionRevision.value = restored.revision

        // A signed-in player's time survives a reboot only together with the restored session.
        val previousCard = prefs.getString("signed_in_account", "").orEmpty()
        signedInAccount.value = restored.cardId ?: if (effectiveRemainingSec > 0) previousCard else ""
        signedInName.value = if (signedInAccount.value.isNotBlank() && signedInAccount.value == previousCard) {
            prefs.getString("signed_in_name", "").orEmpty()
        } else {
            ""
        }

        if (effectiveRemainingSec > 0) {
            sessionTimeRemaining.value = effectiveRemainingSec
            sessionExpiryDeadlineMs.value = effectiveDeadline
            appState.value = if (SessionRules.isArmed(savedState)) SessionState.UNLOCKED_ARMED.code else SessionState.UNLOCKED.code
            Log.d(TAG, "Restored active session: ${effectiveRemainingSec}s remaining (Monotonic deadline: $effectiveDeadline, isReboot=${restored.isReboot}, rev=${restored.revision})")
        } else {
            appState.value = 0
            sessionTimeRemaining.value = 0
            sessionExpiryDeadlineMs.value = 0L
        }

        coinsInserted.value = 0
        val (reason, slotNum, _) = com.pisophone.kiosk.security.KioskActivationManager.getSlotLockdownDetails(context)
        val isLocked = com.pisophone.kiosk.security.KioskActivationManager.isSlotLockedDown(context)
        isSlotExpired.value = isLocked
        slotExpiryMessage.value = reason
        slotNumber.value = slotNum

        if (isLocked) {
            appState.value = 0
            sessionTimeRemaining.value = 0
            sessionExpiryDeadlineMs.value = 0L
            paymentRepo.expireSessionBlocking()
        }

        saveState(savedTxSet)
        savedTxSet
    } catch (e: Exception) {
        Log.e(TAG, "Failed to restore state: ${e.message}")
        emptySet()
    }

    fun getLocalIpAddress(): String {
        var fallbackIp: String? = null
        try {
            val interfaces = java.net.NetworkInterface.getNetworkInterfaces()
            while (interfaces != null && interfaces.hasMoreElements()) {
                val networkInterface = interfaces.nextElement()
                val addresses = networkInterface.inetAddresses
                while (addresses.hasMoreElements()) {
                    val address = addresses.nextElement()
                    if (!address.isLoopbackAddress && address is java.net.Inet4Address) {
                        val ip = address.hostAddress
                        if (ip != null) {
                            if (networkInterface.name.contains("wlan") || networkInterface.name.contains("eth")) {
                                return ip
                            }
                            if (fallbackIp == null) {
                                fallbackIp = ip
                            }
                        }
                    }
                }
            }
        } catch (ex: Exception) {
            Log.w(TAG, "Could not read the local IP address: ${ex.message}")
        }
        return fallbackIp ?: "127.0.0.1"
    }

    fun setArenaMode(active: Boolean, role: Int = 0, stake: Int = 15, showBanner: Boolean = false) {
        val wasActive = isArenaMode.value
        isArenaMode.value = active
        if (active) {
            if (role > 0) arenaPlayerRole.value = role
            if (stake > 0) arenaStakeMinutes.value = stake
            if (showBanner || !wasActive) {
                isArenaBannerVisible.value = true
            }
        } else {
            arenaPlayerRole.value = 0
            isArenaBannerVisible.value = false
        }
    }

    fun dismissArenaBanner() {
        isArenaBannerVisible.value = false
    }
}
