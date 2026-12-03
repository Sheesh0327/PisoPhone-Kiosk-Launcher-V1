package com.pisophone.kiosk.repository

import android.content.Context
import android.os.SystemClock
import android.util.Log
import androidx.room.withTransaction
import com.pisophone.kiosk.db.AppDatabase
import com.pisophone.kiosk.db.AppMetadata
import com.pisophone.kiosk.db.PaidSessionState
import com.pisophone.kiosk.db.PaymentReceipt
import com.pisophone.kiosk.security.KioskSecurity
import com.pisophone.kiosk.util.blockingIo

private val COIN_SESSION = Regex("^tx-b[0-9a-f]+-[0-9a-f]+-[0-9a-f]{8}-s([0-9a-f]{12})$")
private const val ANONYMOUS_COIN_SESSION = "000000000000"

private fun PaymentReceipt.matchesCredit(seconds: Int, amount: Double): Boolean {
    val isLegacyAmount = Math.abs(this.amount) < 0.0001
    // Receipts migrated from the original audit log can have an unknown amount or both values missing.
    return (secondsCredited == 0 && isLegacyAmount) ||
        (secondsCredited == seconds && (isLegacyAmount || Math.abs(this.amount - amount) < 0.0001))
}

private fun coinSessionRefusal(txId: String, amount: Double, readActiveSession: () -> String): PaymentResult? {
    if (amount <= 0) return null
    val owner = COIN_SESSION.matchEntire(txId)?.groupValues?.get(1) ?: return null
    val active = readActiveSession()
    return when {
        owner == ANONYMOUS_COIN_SESSION -> if (active.isNotEmpty()) PaymentResult.NOT_ELIGIBLE else null
        owner != active.substringAfter(':') -> PaymentResult.BANK_ONLY
        else -> null
    }
}

/**
 * Immutable snapshot of active paid session state.
 */
data class SessionSnapshot(
    val deadlineMs: Long,
    val remainingSeconds: Int,
    val revision: Long,
)

/**
 * Result of restoring session state from local persistence.
 */
data class RestoredSessionState(
    val remainingSeconds: Int,
    val deadlineMs: Long,
    val isReboot: Boolean,
    val revision: Long = 0L,
    val cardId: String? = null,
)

/**
 * Result of conditional session expiration inside Room.
 */
data class ExpiryResult(
    val didExpire: Boolean,
    val sessionState: PaidSessionState,
)

data class ClosedSession(val remainingSeconds: Int, val state: PaidSessionState)

/**
 * Repository acting as the single payment-processing and session-balance authority.
 */
class PaymentRepository(
    private val db: AppDatabase,
    private val context: Context? = null,
    private val isEligible: () -> Boolean = { true },
    private val onPaymentApplied: ((txId: String, seconds: Int, amount: Double, snapshot: SessionSnapshot) -> Unit)? = null,
    private val onSessionStateChanged: ((snapshot: SessionSnapshot) -> Unit)? = null,
) {
    companion object {
        private const val TAG = "PaymentRepository"
        const val PREFS_NAME = "kiosk_persistent_state"
        const val KEY_BOOT_COUNT = "BOOT_COUNT"
        const val KEY_PENDING_TX = "pending_transaction_in_flight"
        private const val KEY_CARD_SESSION = "active_card_session"

        /**
         * Device-protected (Direct Boot) storage for boot bookkeeping. Unlike the encrypted
         * credential-protected prefs, this is readable before the user unlocks the device, so a
         * service restart after a crash in the locked state no longer reads a mismatching value
         * and mis-detects a "reboot".
         */
        const val BOOT_STATE_PREFS = "kiosk_boot_state"

        fun bootStatePrefs(ctx: Context): android.content.SharedPreferences =
            KioskSecurity.getDirectBootPrefs(ctx.applicationContext ?: ctx, BOOT_STATE_PREFS)
    }

    constructor(
        db: AppDatabase,
        context: Context,
        onPaymentApplied: ((txId: String, seconds: Int, amount: Double, snapshot: SessionSnapshot) -> Unit)? = null,
        onSessionStateChanged: ((snapshot: SessionSnapshot) -> Unit)? = null,
    ) : this(
        db = db,
        context = context,
        isEligible = { true },
        onPaymentApplied = onPaymentApplied,
        onSessionStateChanged = onSessionStateChanged,
    )

    private val paymentDao = db.paymentDao()

    /** How many receipts the phone holds (AO-08: measured and logged, never pruned). */
    fun receiptCount(): Int = paymentDao.countReceipts()

    /**
     * [holdClock]: a coin put in while the phone is still locked adds its time to the balance without starting the clock. The
     * time starts when the customer finishes paying ([startHeldClock]), so the minutes spent putting in more coins are not
     * taken from the minutes paid for. Time that is already running is simply extended.
     */
    suspend fun creditPayment(
        txId: String,
        seconds: Int,
        amount: Double,
        holdClock: Boolean = false,
        startCardSession: String? = null,
    ): PaymentResult {
        var committedSnapshot: SessionSnapshot? = null

        val result = try {
            db.withTransaction {
                val existing = paymentDao.getReceiptByTxId(txId)
                if (existing != null) {
                    if (existing.matchesCredit(seconds, amount)) {
                        return@withTransaction PaymentResult.ALREADY_APPLIED
                    } else {
                        Log.w(
                            TAG,
                            "Transaction ID conflict for $txId: existing=(s=${existing.secondsCredited}, a=${existing.amount}) vs new=(s=$seconds, a=$amount)",
                        )
                        return@withTransaction PaymentResult.CONFLICT
                    }
                }

                // Read the active card in the same transaction as the timer update and receipt.
                coinSessionRefusal(txId, amount) { paymentDao.getMetadata(KEY_CARD_SESSION).orEmpty() }
                    ?.let { return@withTransaction it }

                if (!isEligible()) {
                    Log.w(TAG, "Payment rejected for $txId: Device/slot is not currently eligible.")
                    return@withTransaction PaymentResult.NOT_ELIGIBLE
                }

                val currentState = paymentDao.getSessionState()
                val nowMonotonic = SystemClock.elapsedRealtime()
                val currentDeadline = currentState?.sessionExpiryDeadlineMs ?: 0L
                val running = currentDeadline > nowMonotonic
                val heldSeconds = heldSeconds(currentState)
                if (startCardSession != null) {
                    // A coin may have arrived while the scan request was in flight.
                    if (running || heldSeconds > 0) return@withTransaction PaymentResult.NOT_ELIGIBLE
                    paymentDao.setMetadata(AppMetadata(KEY_CARD_SESSION, startCardSession))
                    if (seconds == 0) return@withTransaction PaymentResult.APPLIED
                }
                val newDeadline: Long
                val newSessionTime: Int
                if (holdClock && !running) {
                    newDeadline = 0L
                    newSessionTime = heldSeconds + seconds
                } else {
                    newDeadline = if (running) {
                        currentDeadline + (seconds * 1000L)
                    } else {
                        nowMonotonic + ((heldSeconds + seconds) * 1000L)
                    }
                    newSessionTime = ((newDeadline - nowMonotonic) / 1000L).toInt()
                }
                val newRevision = (currentState?.revision ?: 0L) + 1L

                val receipt = PaymentReceipt(
                    txId = txId,
                    secondsCredited = seconds,
                    amount = amount,
                    acceptanceTimestamp = System.currentTimeMillis(),
                )
                val newState = PaidSessionState(
                    id = 1,
                    sessionTimeRemaining = newSessionTime,
                    sessionExpiryDeadlineMs = newDeadline,
                    lastSavedElapsedRealtime = nowMonotonic,
                    revision = newRevision,
                )

                paymentDao.setMetadata(AppMetadata(KEY_PENDING_TX, "$txId:$seconds:$amount"))
                paymentDao.insertReceipt(receipt)
                paymentDao.updateSessionState(newState)
                paymentDao.setMetadata(AppMetadata(KEY_PENDING_TX, ""))

                committedSnapshot = SessionSnapshot(newDeadline, newSessionTime, newRevision)
                PaymentResult.APPLIED
            }
        } catch (e: Exception) {
            Log.e(TAG, "Database transaction failed for txId $txId: ${e.message}", e)
            PaymentResult.FAILED
        }

        committedSnapshot?.takeIf { result == PaymentResult.APPLIED }?.let { notifyApplied(txId, seconds, amount, it) }

        return result
    }

    /**
     * The credit is committed. A callback that throws (a toast, a sound) must not turn it into FAILED:
     * the box would resend a coin that is already credited (APP-10).
     */
    private fun notifyApplied(txId: String, seconds: Int, amount: Double, snapshot: SessionSnapshot) {
        try {
            onPaymentApplied?.invoke(txId, seconds, amount, snapshot)
        } catch (e: Exception) {
            Log.e(TAG, "onPaymentApplied failed after commit for $txId: ${e.message}", e)
        }
        try {
            onSessionStateChanged?.invoke(snapshot)
        } catch (e: Exception) {
            Log.e(TAG, "onSessionStateChanged failed after commit for $txId: ${e.message}", e)
        }
    }

    fun creditPaymentBlocking(
        txId: String,
        seconds: Int,
        amount: Double,
        holdClock: Boolean = false,
        startCardSession: String? = null,
    ): PaymentResult = blockingIo {
        creditPayment(txId, seconds, amount, holdClock, startCardSession)
    }

    /** Time that is paid for but whose clock has not started (no deadline yet). */
    private fun heldSeconds(state: PaidSessionState?): Int =
        if (state != null && state.sessionExpiryDeadlineMs == 0L) maxOf(0, state.sessionTimeRemaining) else 0

    /**
     * Starts the clock on held time: the deadline becomes now plus the held seconds. Does nothing when no time is held or the
     * clock already runs. Returns the new state when it started.
     */
    suspend fun startHeldClock(): PaidSessionState? {
        val started = db.withTransaction {
            val current = paymentDao.getSessionState() ?: return@withTransaction null
            val held = heldSeconds(current)
            if (held <= 0) return@withTransaction null
            val nowMonotonic = SystemClock.elapsedRealtime()
            val state = PaidSessionState(
                id = 1,
                sessionTimeRemaining = held,
                sessionExpiryDeadlineMs = nowMonotonic + held * 1000L,
                lastSavedElapsedRealtime = nowMonotonic,
                revision = current.revision + 1L,
            )
            paymentDao.updateSessionState(state)
            state
        }
        if (started != null) {
            onSessionStateChanged?.invoke(
                SessionSnapshot(started.sessionExpiryDeadlineMs, started.sessionTimeRemaining, started.revision),
            )
        }
        return started
    }

    fun startHeldClockBlocking(): PaidSessionState? = blockingIo { startHeldClock() }

    suspend fun deductTime(secondsDelta: Int, txId: String? = null): PaidSessionState {
        val updatedState = db.withTransaction {
            if (!txId.isNullOrBlank()) {
                val existing = paymentDao.getReceiptByTxId(txId)
                if (existing != null) {
                    val currentState = paymentDao.getSessionState() ?: PaidSessionState(
                        id = 1,
                        sessionTimeRemaining = 0,
                        sessionExpiryDeadlineMs = 0L,
                        lastSavedElapsedRealtime = SystemClock.elapsedRealtime(),
                        revision = 0L,
                    )
                    return@withTransaction currentState
                }
            }

            val currentState = paymentDao.getSessionState()
            val nowMonotonic = SystemClock.elapsedRealtime()
            val curDeadline = currentState?.sessionExpiryDeadlineMs ?: 0L

            val rawSecondsLong = secondsDelta.toLong()
            val positiveSecondsLong = if (rawSecondsLong == Long.MIN_VALUE) Long.MAX_VALUE else Math.abs(rawSecondsLong)
            val deductMs = positiveSecondsLong * 1000L

            val held = heldSeconds(currentState)
            val newDeadline = if (curDeadline > nowMonotonic) {
                maxOf(nowMonotonic, curDeadline - deductMs)
            } else {
                0L
            }
            // Time still held (clock not started) is reduced as it is; running time keeps its deadline.
            val remaining = if (held > 0 && curDeadline <= nowMonotonic) {
                maxOf(0L, held - positiveSecondsLong).toInt()
            } else if (newDeadline > nowMonotonic) {
                ((newDeadline - nowMonotonic) / 1000L).toInt()
            } else {
                0
            }
            val effectiveDeadline = when {
                held > 0 && curDeadline <= nowMonotonic -> 0L
                remaining > 0 -> newDeadline
                else -> 0L
            }
            val newRevision = (currentState?.revision ?: 0L) + 1L

            if (!txId.isNullOrBlank()) {
                val receipt = PaymentReceipt(
                    txId = txId,
                    secondsCredited = -positiveSecondsLong.coerceAtMost(Int.MAX_VALUE.toLong()).toInt(),
                    amount = 0.0,
                    acceptanceTimestamp = System.currentTimeMillis(),
                )
                paymentDao.insertReceipt(receipt)
            }

            val newState = PaidSessionState(
                id = 1,
                sessionTimeRemaining = remaining,
                sessionExpiryDeadlineMs = effectiveDeadline,
                lastSavedElapsedRealtime = nowMonotonic,
                revision = newRevision,
            )
            paymentDao.updateSessionState(newState)
            newState
        }
        onSessionStateChanged?.invoke(
            SessionSnapshot(updatedState.sessionExpiryDeadlineMs, updatedState.sessionTimeRemaining, updatedState.revision),
        )
        return updatedState
    }

    fun deductTimeBlocking(secondsDelta: Int, txId: String? = null): PaidSessionState = blockingIo {
        deductTime(secondsDelta, txId)
    }

    /**
     * Unconditionally terminates the active paid session by committing 0 remaining time and deadline in Room.
     * Returns the time that was still on the clock so a card sign-out can report it to the box.
     */
    suspend fun expireSession(): ClosedSession {
        val (remaining, newState) = db.withTransaction {
            val currentState = paymentDao.getSessionState()
            val nowMonotonic = SystemClock.elapsedRealtime()
            val remaining = if (currentState != null && currentState.sessionExpiryDeadlineMs > 0L) {
                ((currentState.sessionExpiryDeadlineMs - nowMonotonic) / 1000L).coerceIn(0L, Int.MAX_VALUE.toLong()).toInt()
            } else {
                heldSeconds(currentState)
            }
            val newRevision = (currentState?.revision ?: 0L) + 1L
            val state = PaidSessionState(
                id = 1,
                sessionTimeRemaining = 0,
                sessionExpiryDeadlineMs = 0L,
                lastSavedElapsedRealtime = nowMonotonic,
                revision = newRevision,
            )
            paymentDao.updateSessionState(state)
            paymentDao.setMetadata(AppMetadata(KEY_CARD_SESSION, ""))
            remaining to state
        }
        onSessionStateChanged?.invoke(SessionSnapshot(0L, 0, newState.revision))
        return ClosedSession(remaining, newState)
    }

    fun expireSessionBlocking(): PaidSessionState = blockingIo {
        expireSession().state
    }

    /**
     * Checks if the active paid session deadline in Room has actually expired before clearing.
     * Clears balance ONLY if the database deadline has expired.
     */
    suspend fun expireSessionIfDue(): ExpiryResult {
        var didExpire = false
        val state = db.withTransaction {
            val currentState = paymentDao.getSessionState()
            val nowMonotonic = SystemClock.elapsedRealtime()
            if (currentState == null) {
                val fallback = PaidSessionState(
                    id = 1,
                    sessionTimeRemaining = 0,
                    sessionExpiryDeadlineMs = 0L,
                    lastSavedElapsedRealtime = nowMonotonic,
                    revision = 0L,
                )
                return@withTransaction fallback
            }

            val isDue = currentState.sessionExpiryDeadlineMs > 0L && nowMonotonic >= currentState.sessionExpiryDeadlineMs
            if (isDue) {
                didExpire = true
                val newRevision = currentState.revision + 1L
                val clearedState = PaidSessionState(
                    id = 1,
                    sessionTimeRemaining = 0,
                    sessionExpiryDeadlineMs = 0L,
                    lastSavedElapsedRealtime = nowMonotonic,
                    revision = newRevision,
                )
                paymentDao.updateSessionState(clearedState)
                paymentDao.setMetadata(AppMetadata(KEY_CARD_SESSION, ""))
                clearedState
            } else {
                currentState
            }
        }

        if (didExpire) {
            onSessionStateChanged?.invoke(SessionSnapshot(0L, 0, state.revision))
        }

        return ExpiryResult(didExpire = didExpire, sessionState = state)
    }

    suspend fun adjustSessionTime(durationSeconds: Int): PaidSessionState {
        val newState = db.withTransaction {
            val currentState = paymentDao.getSessionState()
            val nowMonotonic = SystemClock.elapsedRealtime()
            // Never shrink a paid balance: an admin bypass guarantees AT LEAST durationSeconds,
            // i.e. remaining = max(currentRemaining, durationSeconds).
            val currentDeadline = currentState?.sessionExpiryDeadlineMs ?: 0L
            val activeDeadline = if (currentDeadline > nowMonotonic) {
                currentDeadline
            } else if (heldSeconds(currentState) > 0) {
                nowMonotonic + heldSeconds(currentState) * 1000L
            } else {
                0L
            }
            val requestedDeadline = if (durationSeconds > 0) nowMonotonic + (durationSeconds * 1000L) else 0L
            val newDeadline = maxOf(activeDeadline, requestedDeadline)
            val remaining = if (newDeadline > nowMonotonic) ((newDeadline - nowMonotonic) / 1000L).toInt() else 0
            val newRevision = (currentState?.revision ?: 0L) + 1L
            val state = PaidSessionState(
                id = 1,
                sessionTimeRemaining = remaining,
                sessionExpiryDeadlineMs = newDeadline,
                lastSavedElapsedRealtime = nowMonotonic,
                revision = newRevision,
            )
            paymentDao.updateSessionState(state)
            state
        }
        onSessionStateChanged?.invoke(
            SessionSnapshot(newState.sessionExpiryDeadlineMs, newState.sessionTimeRemaining, newState.revision),
        )
        return newState
    }

    fun adjustSessionTimeBlocking(durationSeconds: Int): PaidSessionState = blockingIo {
        adjustSessionTime(durationSeconds)
    }

    fun resetSessionBlocking(): PaidSessionState = expireSessionBlocking()

    /**
     * Checkpoints countdown progress for recovery if snapshot revision matches database revision.
     * Calculates remaining time directly from the database's authoritative deadline without
     * overwriting the deadline itself.
     */
    suspend fun checkpointSession(snapshotRevision: Long) {
        db.withTransaction {
            val current = paymentDao.getSessionState() ?: return@withTransaction
            if (current.revision != snapshotRevision) {
                Log.d(TAG, "Ignoring stale checkpoint: DB rev (${current.revision}) != snapshot rev ($snapshotRevision)")
                return@withTransaction
            }
            val nowMonotonic = SystemClock.elapsedRealtime()
            val remaining = if (current.sessionExpiryDeadlineMs > nowMonotonic) {
                ((current.sessionExpiryDeadlineMs - nowMonotonic) / 1000L).toInt()
            } else if (current.sessionExpiryDeadlineMs == 0L) {
                heldSeconds(current)
            } else {
                0
            }
            val updated = current.copy(
                sessionTimeRemaining = remaining,
                lastSavedElapsedRealtime = nowMonotonic,
            )
            paymentDao.updateSessionState(updated)
        }
    }

    suspend fun recoverUncommittedTransactions(nowMonotonic: Long = SystemClock.elapsedRealtime()) {
        // 1. Recover / clear incomplete pending transaction marker
        val pendingTx = paymentDao.getMetadata(KEY_PENDING_TX)
        if (!pendingTx.isNullOrBlank()) {
            val parts = pendingTx.split(":")
            if (parts.size >= 3) {
                val txId = parts[0]
                val existingReceipt = paymentDao.getReceiptByTxId(txId)
                if (existingReceipt != null) {
                    Log.i(TAG, "Startup recovery: In-flight transaction $txId was already committed.")
                } else {
                    Log.w(TAG, "Startup recovery: Rolling back uncommitted in-flight transaction $txId")
                }
            }
            paymentDao.setMetadata(AppMetadata(KEY_PENDING_TX, ""))
        }

        // 2. Inspect and sanitize PaidSessionState
        val currentState = paymentDao.getSessionState()
        if (currentState != null) {
            var sanitizedRemaining = currentState.sessionTimeRemaining
            var sanitizedDeadline = currentState.sessionExpiryDeadlineMs
            var needsUpdate = false

            if (sanitizedRemaining < 0) {
                sanitizedRemaining = 0
                sanitizedDeadline = 0L
                needsUpdate = true
            }
            if (sanitizedDeadline < 0L) {
                sanitizedDeadline = 0L
                sanitizedRemaining = 0
                needsUpdate = true
            }

            if (needsUpdate) {
                paymentDao.updateSessionState(
                    currentState.copy(
                        sessionTimeRemaining = sanitizedRemaining,
                        sessionExpiryDeadlineMs = sanitizedDeadline,
                        lastSavedElapsedRealtime = nowMonotonic,
                        revision = currentState.revision + 1L,
                    ),
                )
            }
        }
    }

    fun restoreSessionState(ctx: Context? = context): RestoredSessionState = blockingIo {
        val effectiveCtx = ctx ?: context
        val bootPrefs = effectiveCtx?.let { bootStatePrefs(it) }
        val currentBootCount = if (effectiveCtx != null) {
            try {
                android.provider.Settings.Global.getInt(
                    effectiveCtx.contentResolver,
                    android.provider.Settings.Global.BOOT_COUNT,
                    -1,
                )
            } catch (e: Exception) {
                -1
            }
        } else {
            -1
        }
        val lastSavedBootCount = when {
            bootPrefs == null -> -1
            bootPrefs.contains(KEY_BOOT_COUNT) -> bootPrefs.getInt(KEY_BOOT_COUNT, -1)
            // Upgrade: older releases kept the counter in the encrypted prefs store.
            else -> try {
                effectiveCtx?.let { KioskSecurity.getEncryptedPreferences(it).getInt(KEY_BOOT_COUNT, -1) } ?: -1
            } catch (e: Exception) {
                -1
            }
        }
        val isBootCountChanged = if (currentBootCount != -1) {
            val changed = lastSavedBootCount != -1 && currentBootCount != lastSavedBootCount
            bootPrefs?.edit()?.putInt(KEY_BOOT_COUNT, currentBootCount)?.commit()
            changed
        } else {
            false
        }

        val (snapshot, isReboot, cardId) = db.withTransaction {
            val nowMonotonic = SystemClock.elapsedRealtime()
            recoverUncommittedTransactions(nowMonotonic)

            val paidState = paymentDao.getSessionState()
            if (paidState == null) {
                return@withTransaction Triple(SessionSnapshot(0L, 0, 0L), false, paymentDao.getMetadata(KEY_CARD_SESSION))
            }

            val savedDeadline = paidState.sessionExpiryDeadlineMs
            val savedTime = paidState.sessionTimeRemaining
            val lastSavedElapsed = paidState.lastSavedElapsedRealtime

            val monotonicRebootDetected = lastSavedElapsed > 0L && nowMonotonic < lastSavedElapsed
            val rebootDetected = isBootCountChanged || monotonicRebootDetected
            if (currentBootCount == -1 && monotonicRebootDetected) {
                val nextCount = (lastSavedBootCount.takeIf { it >= 0 } ?: 0) + 1
                bootPrefs?.edit()?.putInt(KEY_BOOT_COUNT, nextCount)?.commit()
            }

            val effectiveRemainingSec: Int
            val effectiveDeadline: Long
            var updatedRevision = paidState.revision

            if (rebootDetected) {
                // Monotonic deadlines from the previous boot are meaningless now. Resume from the
                // last checkpointed balance (written every few seconds while the session runs).
                // Do NOT subtract uptime since boot: that time was spent booting with the kiosk
                // locked, and on a false reboot detection it would wipe the customer's balance.
                effectiveRemainingSec = maxOf(0, savedTime)
                effectiveDeadline = if (effectiveRemainingSec > 0) nowMonotonic + (effectiveRemainingSec * 1000L) else 0L
                updatedRevision += 1L
                paymentDao.updateSessionState(
                    PaidSessionState(
                        id = 1,
                        sessionTimeRemaining = effectiveRemainingSec,
                        sessionExpiryDeadlineMs = effectiveDeadline,
                        lastSavedElapsedRealtime = nowMonotonic,
                        revision = updatedRevision,
                    ),
                )
            } else if (savedDeadline > nowMonotonic) {
                effectiveDeadline = savedDeadline
                effectiveRemainingSec = ((savedDeadline - nowMonotonic) / 1000L).toInt()
            } else if (savedDeadline != 0L) {
                effectiveRemainingSec = 0
                effectiveDeadline = 0L
                updatedRevision += 1L
                paymentDao.updateSessionState(
                    PaidSessionState(
                        id = 1,
                        sessionTimeRemaining = 0,
                        sessionExpiryDeadlineMs = 0L,
                        lastSavedElapsedRealtime = nowMonotonic,
                        revision = updatedRevision,
                    ),
                )
            } else {
                effectiveRemainingSec = maxOf(0, savedTime)
                effectiveDeadline = 0L
            }

            if (savedDeadline > 0L && effectiveRemainingSec == 0 && effectiveDeadline == 0L) {
                paymentDao.setMetadata(AppMetadata(KEY_CARD_SESSION, ""))
            }
            Triple(
                SessionSnapshot(effectiveDeadline, effectiveRemainingSec, updatedRevision),
                rebootDetected,
                paymentDao.getMetadata(KEY_CARD_SESSION),
            )
        }

        onSessionStateChanged?.invoke(snapshot)
        RestoredSessionState(
            snapshot.remainingSeconds,
            snapshot.deadlineMs,
            isReboot,
            snapshot.revision,
            cardId?.substringBefore(':'),
        )
    }

    fun getSessionState(): PaidSessionState? = paymentDao.getSessionState()
}
