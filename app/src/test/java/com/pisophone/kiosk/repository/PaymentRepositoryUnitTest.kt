package com.pisophone.kiosk.repository

import android.content.Context
import android.os.SystemClock
import androidx.room.Room
import androidx.test.core.app.ApplicationProvider
import com.pisophone.kiosk.db.AppDatabase
import com.pisophone.kiosk.db.PaidSessionState
import com.pisophone.kiosk.service.KioskStateManager
import kotlinx.coroutines.async
import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner

@RunWith(RobolectricTestRunner::class)
class PaymentRepositoryUnitTest {
    private lateinit var context: Context
    private lateinit var db: AppDatabase
    private var isEligibleState = true

    @Before
    fun setUp() {
        context = ApplicationProvider.getApplicationContext()
        val deviceContext = context.createDeviceProtectedStorageContext()
        deviceContext.getSharedPreferences(PaymentRepository.PREFS_NAME, Context.MODE_PRIVATE)
            .edit()
            .clear()
            .commit()

        db = Room.inMemoryDatabaseBuilder(context, AppDatabase::class.java)
            .allowMainThreadQueries()
            .build()
        isEligibleState = true
    }

    @After
    fun tearDown() {
        val deviceContext = context.createDeviceProtectedStorageContext()
        deviceContext.getSharedPreferences(PaymentRepository.PREFS_NAME, Context.MODE_PRIVATE)
            .edit()
            .clear()
            .commit()
        db.close()
    }

    @Test
    fun testFirstCreditReturnsAppliedAndPersistsState() = runBlocking {
        var appliedCount = 0
        val repository = PaymentRepository(
            db = db,
            isEligible = { isEligibleState },
            onPaymentApplied = { _, _, _, _ -> appliedCount++ },
        )

        val txId = "tx-1001"
        val result = repository.creditPayment(txId = txId, seconds = 600, amount = 5.0)

        assertEquals("First credit should return APPLIED", PaymentResult.APPLIED, result)
        assertEquals("Post-commit callback called once", 1, appliedCount)

        val receipt = db.paymentDao().getReceiptByTxId(txId)
        assertNotNull("Receipt must be persisted", receipt)
        assertEquals(txId, receipt?.txId)
        assertEquals(600, receipt?.secondsCredited)
        assertEquals(5.0, receipt?.amount ?: 0.0, 0.001)

        val sessionState = repository.getSessionState()
        assertNotNull("Session state must be saved", sessionState)
        assertTrue("Session time remaining must be > 0", (sessionState?.sessionTimeRemaining ?: 0) > 0)
        assertEquals("Revision must be 1 on first credit", 1L, sessionState?.revision)
    }

    @Test
    fun testLateCardCoinBanksInsteadOfExtendingReplacementSession() = runBlocking {
        val repository = PaymentRepository(db)
        assertEquals(PaymentResult.APPLIED, repository.creditPayment("acct-a", 300, 0.0, startCardSession = "1:000000000001"))
        val credited = "tx-b1-1-00000000-s000000000001"
        assertEquals(PaymentResult.APPLIED, repository.creditPayment(credited, 60, 1.0))
        val (savedRemaining, _) = repository.expireSession()
        assertTrue(savedRemaining in 355..360)
        assertEquals(PaymentResult.APPLIED, repository.creditPayment("acct-b", 120, 0.0, startCardSession = "2:000000000002"))
        val deadline = repository.getSessionState()?.sessionExpiryDeadlineMs

        val restarted = PaymentRepository(db)
        val delayed = "tx-b1-2-00000000-s000000000001"
        assertEquals(PaymentResult.BANK_ONLY, restarted.creditPayment(delayed, 60, 1.0))
        assertEquals(PaymentResult.ALREADY_APPLIED, restarted.creditPayment(credited, 60, 1.0))
        assertEquals(PaymentResult.BANK_ONLY, restarted.creditPayment(delayed, 60, 1.0))
        assertEquals(null, db.paymentDao().getReceiptByTxId(delayed))
        assertEquals(deadline, restarted.getSessionState()?.sessionExpiryDeadlineMs)
        assertEquals("2", restarted.restoreSessionState().cardId)
    }

    @Test
    fun testSignOutSerializesWithCoinDelivery() = runBlocking {
        val repository = PaymentRepository(db)
        assertEquals(PaymentResult.APPLIED, repository.creditPayment("acct-a", 300, 0.0, startCardSession = "1:000000000001"))
        val coin = "tx-b1-1-00000000-s000000000001"
        val delivery = async { repository.creditPayment(coin, 60, 1.0) }
        val signOut = async { repository.expireSession() }
        val closingBalance = signOut.await().remainingSeconds
        when (val result = delivery.await()) {
            PaymentResult.APPLIED -> assertTrue(closingBalance in 355..360)
            PaymentResult.BANK_ONLY -> assertTrue(closingBalance in 295..300)
            else -> throw AssertionError("Unexpected payment result: $result")
        }
        assertEquals(0, repository.getSessionState()?.sessionTimeRemaining)
        assertEquals(PaymentResult.APPLIED, repository.creditPayment("acct-a-again", 60, 0.0, startCardSession = "1:000000000002"))
        // The same card signed in again still has a different session.
        val delayed = "tx-b1-2-00000000-s000000000001"
        assertEquals(PaymentResult.BANK_ONLY, repository.creditPayment(delayed, 60, 1.0))
        assertEquals(60, repository.getSessionState()?.sessionTimeRemaining)
    }

    @Test
    fun testAnonymousCoinWaitsUntilCardSessionCloses() = runBlocking {
        val repository = PaymentRepository(db)
        val coin = "tx-b1-1-00000000-s000000000000"
        assertEquals(PaymentResult.APPLIED, repository.creditPayment("acct-a", 0, 0.0, startCardSession = "1:000000000001"))
        assertEquals("1", repository.restoreSessionState().cardId)
        assertEquals(PaymentResult.NOT_ELIGIBLE, repository.creditPayment(coin, 60, 1.0))
        repository.expireSession()
        assertEquals(PaymentResult.APPLIED, repository.creditPayment(coin, 60, 1.0))
        assertEquals(PaymentResult.ALREADY_APPLIED, repository.creditPayment(coin, 60, 1.0))
        assertEquals(PaymentResult.NOT_ELIGIBLE, repository.creditPayment("acct-b", 60, 0.0, startCardSession = "2:000000000002"))
        assertEquals("", repository.restoreSessionState().cardId)
    }

    @Test
    fun testDuplicateReceiptReturnsAlreadyAppliedWithoutExtendingTime() = runBlocking {
        var appliedCount = 0
        val repository = PaymentRepository(
            db = db,
            isEligible = { isEligibleState },
            onPaymentApplied = { _, _, _, _ -> appliedCount++ },
        )

        val txId = "tx-1002"
        val result1 = repository.creditPayment(txId = txId, seconds = 300, amount = 1.0)
        assertEquals(PaymentResult.APPLIED, result1)
        assertEquals(1, appliedCount)

        val deadlineAfterFirst = repository.getSessionState()?.sessionExpiryDeadlineMs ?: 0L

        val result2 = repository.creditPayment(txId = txId, seconds = 300, amount = 1.0)
        assertEquals("Duplicate identical payment returns ALREADY_APPLIED", PaymentResult.ALREADY_APPLIED, result2)
        assertEquals("Post-commit callback must NOT fire on duplicate", 1, appliedCount)

        val deadlineAfterSecond = repository.getSessionState()?.sessionExpiryDeadlineMs ?: 0L
        assertEquals("Session deadline must NOT extend on duplicate", deadlineAfterFirst, deadlineAfterSecond)
    }

    @Test
    fun testRedeliveryStormCreditsEachCoinExactlyOnce() = runBlocking {
        var applied = 0
        val repository = PaymentRepository(
            db = db,
            isEligible = { isEligibleState },
            onPaymentApplied = { _, _, _, _ -> applied++ },
        )

        // The box retries every unacknowledged coin, so the phone sees each tx_id many times, interleaved.
        val results = mutableListOf<PaymentResult>()
        repeat(5) {
            results += repository.creditPayment(txId = "tx-b7-1-0000000a", seconds = 600, amount = 5.0)
            results += repository.creditPayment(txId = "tx-b7-2-0000000b", seconds = 120, amount = 1.0)
        }

        assertEquals(2, results.count { it == PaymentResult.APPLIED })
        assertEquals(8, results.count { it == PaymentResult.ALREADY_APPLIED })
        assertEquals("Each coin must trigger the credit callback once", 2, applied)
        val remaining = repository.getSessionState()?.sessionTimeRemaining ?: 0
        // 600 s + 120 s credited once each (a little may have elapsed while the test ran)
        assertTrue("Balance must be about 720 s, was $remaining", remaining in 700..720)
    }

    @Test
    fun testConflictingValuesReturnConflict() = runBlocking {
        val repository = PaymentRepository(
            db = db,
            isEligible = { isEligibleState },
        )

        val txId = "tx-1003"
        val res1 = repository.creditPayment(txId = txId, seconds = 300, amount = 1.0)
        assertEquals(PaymentResult.APPLIED, res1)

        val resDiffSeconds = repository.creditPayment(txId = txId, seconds = 600, amount = 1.0)
        assertEquals("Different seconds returns CONFLICT", PaymentResult.CONFLICT, resDiffSeconds)

        val resDiffAmount = repository.creditPayment(txId = txId, seconds = 300, amount = 5.0)
        assertEquals("Different amount returns CONFLICT", PaymentResult.CONFLICT, resDiffAmount)
    }

    @Test
    fun testNotEligibleRejectsNewPayment() = runBlocking {
        isEligibleState = false
        val repository = PaymentRepository(
            db = db,
            isEligible = { isEligibleState },
        )

        val txId = "tx-1004"
        val result = repository.creditPayment(txId = txId, seconds = 300, amount = 1.0)
        assertEquals("New payment rejected when not eligible", PaymentResult.NOT_ELIGIBLE, result)

        val receipt = db.paymentDao().getReceiptByTxId(txId)
        assertEquals("No receipt must be saved when not eligible", null, receipt)
    }

    @Test
    fun testDeductTimeDecreasesBalanceAndIncrementsRevision() = runBlocking {
        val repository = PaymentRepository(db = db, isEligible = { true })
        val initial = repository.adjustSessionTime(1200)
        assertEquals(1L, initial.revision)

        val updated = repository.deductTime(300)
        assertTrue("Time remaining should decrease", updated.sessionTimeRemaining <= 900)
        assertEquals("Revision must increment on deduction", 2L, updated.revision)

        val persisted = repository.getSessionState()
        assertEquals(updated.sessionTimeRemaining, persisted?.sessionTimeRemaining)
        assertEquals(2L, persisted?.revision)
    }

    @Test
    fun testExpireSessionResetsBalanceAndIncrementsRevision() = runBlocking {
        val repository = PaymentRepository(db = db, isEligible = { true })
        val initial = repository.adjustSessionTime(1200)
        assertEquals(1L, initial.revision)

        val expired = repository.expireSession().state
        assertEquals(0, expired.sessionTimeRemaining)
        assertEquals(0L, expired.sessionExpiryDeadlineMs)
        assertEquals(2L, expired.revision)

        val persisted = repository.getSessionState()
        assertEquals(0, persisted?.sessionTimeRemaining)
        assertEquals(0L, persisted?.sessionExpiryDeadlineMs)
        assertEquals(2L, persisted?.revision)
    }

    @Test
    fun testConditionalExpiryKeepsNewlyPurchasedTimeWhenTimerReadsExpiredDeadline() = runBlocking {
        val repository = PaymentRepository(db = db, isEligible = { true })
        val now = SystemClock.elapsedRealtime()

        // 1. Initial state: expired deadline in the past
        val expiredState = PaidSessionState(
            id = 1,
            sessionTimeRemaining = 0,
            sessionExpiryDeadlineMs = now - 5000L,
            lastSavedElapsedRealtime = now - 6000L,
            revision = 1L,
        )
        db.paymentDao().updateSessionState(expiredState)

        // 2. Timer reads the expired deadline snapshot
        val timerObservedDeadline = expiredState.sessionExpiryDeadlineMs
        assertTrue("Timer observes expired deadline", timerObservedDeadline <= now)

        // 3. Concurrently, a new payment is committed
        val paymentResult = repository.creditPayment("tx-new-topup", 600, 5.0)
        assertEquals(PaymentResult.APPLIED, paymentResult)

        val stateAfterPayment = repository.getSessionState()!!
        assertTrue("State deadline extended into future", stateAfterPayment.sessionExpiryDeadlineMs > now)
        assertEquals(2L, stateAfterPayment.revision)

        // 4. Timer's delayed handler runs expireSessionIfDue()
        val expiryResult = repository.expireSessionIfDue()
        assertFalse("Expiration must NOT happen because DB deadline was extended", expiryResult.didExpire)
        assertEquals("Newly purchased deadline must remain", stateAfterPayment.sessionExpiryDeadlineMs, expiryResult.sessionState.sessionExpiryDeadlineMs)
        assertTrue("Newly purchased time remaining must remain", expiryResult.sessionState.sessionTimeRemaining > 0)
    }

    @Test
    fun testCaptureCheckpointDeductionResetConflictRejectsStaleCheckpoint() = runBlocking {
        val repository = PaymentRepository(db = db, isEligible = { true })
        repository.adjustSessionTime(1000)
        val stateInitial = repository.getSessionState()!!
        val capturedRevision = stateInitial.revision
        assertEquals(1L, capturedRevision)

        // Admin resets or deducts time
        repository.expireSession()
        val stateAfterReset = repository.getSessionState()!!
        assertEquals(0, stateAfterReset.sessionTimeRemaining)
        assertEquals(0L, stateAfterReset.sessionExpiryDeadlineMs)
        assertEquals(2L, stateAfterReset.revision)

        // Stale timer tries to submit checkpoint with capturedRevision (1)
        repository.checkpointSession(capturedRevision)

        val stateAfterStaleCheckpoint = repository.getSessionState()!!
        assertEquals("Stale checkpoint must be ignored; balance remains 0", 0, stateAfterStaleCheckpoint.sessionTimeRemaining)
        assertEquals("Authoritative deadline remains 0", 0L, stateAfterStaleCheckpoint.sessionExpiryDeadlineMs)
        assertEquals("Revision remains 2", 2L, stateAfterStaleCheckpoint.revision)
    }

    @Test
    fun testSerializedStateUpdateRetainsNewerRevisionWhenDeliveredInReverseOrder() {
        val stateManager = KioskStateManager(context)
        val now = SystemClock.elapsedRealtime()

        val snapshot1 = SessionSnapshot(deadlineMs = now + 300_000L, remainingSeconds = 300, revision = 1L)
        val snapshot2 = SessionSnapshot(deadlineMs = now + 600_000L, remainingSeconds = 600, revision = 2L)

        // Apply snapshot 2 first
        val applied2 = stateManager.applySessionUpdate(snapshot2)
        assertTrue("Newer snapshot applied", applied2)
        assertEquals(2L, stateManager.sessionRevision.value)
        assertEquals(600, stateManager.sessionTimeRemaining.value)

        // Apply snapshot 1 in reverse order
        val applied1 = stateManager.applySessionUpdate(snapshot1)
        assertFalse("Older snapshot must be rejected", applied1)
        assertEquals("State manager must retain newer revision 2", 2L, stateManager.sessionRevision.value)
        assertEquals("State manager must retain newer time 600s", 600, stateManager.sessionTimeRemaining.value)
    }

    @Test
    fun testCreditPublishedAfterExpirationCommitBeforeUiHandlerKeepsUnlockedStateAndNewCredit() = runBlocking {
        val stateManager = KioskStateManager(context)
        val repository = PaymentRepository(db = db, isEligible = { true })

        // 1. Start an initial session that expires
        repository.adjustSessionTime(10)
        val initialSession = repository.getSessionState()!!
        assertEquals(1L, initialSession.revision)
        stateManager.applySessionUpdate(
            deadlineMs = initialSession.sessionExpiryDeadlineMs,
            remainingSeconds = initialSession.sessionTimeRemaining,
            revision = initialSession.revision,
            targetAppState = 2, // Unlocked
        )
        assertEquals(2, stateManager.appState.value)

        // Advance monotonic clock so deadline is expired
        org.robolectric.shadows.ShadowSystemClock.advanceBy(java.time.Duration.ofSeconds(15))

        // 2. Expiration commits revision 2 in Room
        val expiryResult = repository.expireSessionIfDue()
        assertTrue("Expiration should commit", expiryResult.didExpire)
        assertEquals(2L, expiryResult.sessionState.revision)
        assertEquals(0, expiryResult.sessionState.sessionTimeRemaining)
        val delayedExpiryState = expiryResult.sessionState

        // 3. Before the UI handler for expiration runs, a new payment commits in Room and publishes revision 3
        val paymentResult = repository.creditPayment("tx-race-1", 600, 5.0)
        assertEquals(PaymentResult.APPLIED, paymentResult)
        val paymentState = repository.getSessionState()!!
        assertEquals(3L, paymentState.revision)
        assertTrue(paymentState.sessionTimeRemaining >= 595)

        // Payment handler publishes state update with targetAppState = 2 (unlocked)
        val appliedPayment = stateManager.applySessionUpdate(
            deadlineMs = paymentState.sessionExpiryDeadlineMs,
            remainingSeconds = paymentState.sessionTimeRemaining,
            revision = paymentState.revision,
            targetAppState = 2,
        )
        assertTrue("Payment update must be applied", appliedPayment)
        assertEquals(3L, stateManager.sessionRevision.value)
        assertEquals(paymentState.sessionTimeRemaining, stateManager.sessionTimeRemaining.value)
        assertEquals(2, stateManager.appState.value)

        // 4. Delayed expiration UI handler now runs with delayedExpiryState (rev 2, targetAppState = 0)
        var announcedWarning = false
        var lockedScreen = false
        val appliedExpiry = stateManager.applySessionUpdate(
            deadlineMs = delayedExpiryState.sessionExpiryDeadlineMs,
            remainingSeconds = delayedExpiryState.sessionTimeRemaining,
            revision = delayedExpiryState.revision,
            targetAppState = 0,
        )
        if (appliedExpiry) {
            announcedWarning = true
            lockedScreen = true
        }

        // 5. Verify the stale expiration was rejected and phone remains unlocked with new balance
        assertFalse("Stale expiration update must be rejected", appliedExpiry)
        assertFalse("Time expired announcement must NOT be triggered", announcedWarning)
        assertFalse("Screen must NOT be locked", lockedScreen)
        assertEquals("Session revision remains 3L", 3L, stateManager.sessionRevision.value)
        assertEquals("Session time remaining remains the purchased time", paymentState.sessionTimeRemaining, stateManager.sessionTimeRemaining.value)
        assertEquals("App state remains unlocked (2)", 2, stateManager.appState.value)
    }

    @Test
    fun testRebootRecoveryRebuildsSessionDeadlineUsingElapsedRealtime() = runBlocking {
        val nowMonotonic = SystemClock.elapsedRealtime()
        val prevBootElapsed = nowMonotonic + 1000_000L // Larger than current -> indicates reboot
        val savedRemaining = 300

        db.paymentDao().updateSessionState(
            PaidSessionState(
                id = 1,
                sessionTimeRemaining = savedRemaining,
                sessionExpiryDeadlineMs = prevBootElapsed + 300_000L,
                lastSavedElapsedRealtime = prevBootElapsed,
                revision = 10L,
            ),
        )

        val repository = PaymentRepository(db = db, context = context, isEligible = { true })
        val restored = repository.restoreSessionState(context)

        assertTrue("Reboot must be detected", restored.isReboot)
        val expectedRemaining = savedRemaining
        assertEquals("Remaining time must equal last checkpointed balance (boot uptime is not charged)", expectedRemaining, restored.remainingSeconds)
        assertEquals("Monotonic deadline must be now + remainingMs", nowMonotonic + (expectedRemaining * 1000L), restored.deadlineMs)
        assertEquals(11L, restored.revision)
    }

    @Test
    fun testBootCountChangeTriggersRebootRecovery() = runBlocking {
        val bootPrefs = PaymentRepository.bootStatePrefs(context)
        bootPrefs.edit().putInt(PaymentRepository.KEY_BOOT_COUNT, 1).commit()

        val nowMonotonic = SystemClock.elapsedRealtime()
        // lastSavedElapsed is LESS than nowMonotonic so monotonic check alone would NOT detect reboot
        val lastSavedElapsed = maxOf(1L, nowMonotonic - 5000L)
        val savedRemaining = 600

        db.paymentDao().updateSessionState(
            PaidSessionState(
                id = 1,
                sessionTimeRemaining = savedRemaining,
                sessionExpiryDeadlineMs = nowMonotonic + 600_000L,
                lastSavedElapsedRealtime = lastSavedElapsed,
                revision = 5L,
            ),
        )

        // Simulate new boot count by updating Settings.Global.BOOT_COUNT or synthetic boot count
        android.provider.Settings.Global.putInt(context.contentResolver, android.provider.Settings.Global.BOOT_COUNT, 2)

        val repository = PaymentRepository(db = db, context = context, isEligible = { true })
        val restored = repository.restoreSessionState(context)

        assertTrue("Reboot must be detected via BOOT_COUNT change", restored.isReboot)
        assertEquals(savedRemaining, restored.remainingSeconds)
        assertEquals(6L, restored.revision)
        assertEquals(2, bootPrefs.getInt(PaymentRepository.KEY_BOOT_COUNT, -1))
    }

    @Test
    fun testLegacyBootCountIsMigratedOnUpgrade() = runBlocking {
        com.pisophone.kiosk.security.KioskSecurity.getEncryptedPreferences(context)
            .edit().putInt(PaymentRepository.KEY_BOOT_COUNT, 1).commit()

        val nowMonotonic = SystemClock.elapsedRealtime()
        db.paymentDao().updateSessionState(
            PaidSessionState(
                id = 1,
                sessionTimeRemaining = 600,
                sessionExpiryDeadlineMs = nowMonotonic + 600_000L,
                lastSavedElapsedRealtime = maxOf(1L, nowMonotonic - 5000L),
                revision = 5L,
            ),
        )
        android.provider.Settings.Global.putInt(context.contentResolver, android.provider.Settings.Global.BOOT_COUNT, 2)

        val repository = PaymentRepository(db = db, context = context, isEligible = { true })
        val restored = repository.restoreSessionState(context)

        assertTrue("Reboot must be detected from the pre-upgrade boot counter", restored.isReboot)
        assertEquals(600, restored.remainingSeconds)
        assertEquals(2, PaymentRepository.bootStatePrefs(context).getInt(PaymentRepository.KEY_BOOT_COUNT, -1))
    }

    @Test
    fun testSameBootCountDoesNotTriggerFalseRebootAfterCrash() = runBlocking {
        val nowMonotonic = SystemClock.elapsedRealtime()
        android.provider.Settings.Global.putInt(context.contentResolver, android.provider.Settings.Global.BOOT_COUNT, 7)
        PaymentRepository.bootStatePrefs(context).edit().putInt(PaymentRepository.KEY_BOOT_COUNT, 7).commit()

        db.paymentDao().updateSessionState(
            PaidSessionState(
                id = 1,
                sessionTimeRemaining = 600,
                sessionExpiryDeadlineMs = nowMonotonic + 600_000L,
                lastSavedElapsedRealtime = maxOf(1L, nowMonotonic - 1000L),
                revision = 3L,
            ),
        )

        val repository = PaymentRepository(db = db, context = context, isEligible = { true })
        val restored = repository.restoreSessionState(context)

        assertFalse("Process restart in the same boot must not be treated as reboot", restored.isReboot)
        assertEquals("Original monotonic deadline must be kept", nowMonotonic + 600_000L, restored.deadlineMs)
    }

    @Test
    fun testAdminBypassNeverShrinksExistingBalance() = runBlocking {
        val repository = PaymentRepository(db = db, isEligible = { true })
        assertEquals(PaymentResult.APPLIED, repository.creditPayment("tx-big", 3600, 50.0))

        val bypassed = repository.adjustSessionTime(900)
        assertTrue("Bypass must keep the larger paid balance", bypassed.sessionTimeRemaining >= 3590)

        val emptyRepoState = repository.expireSession().state
        assertEquals(0, emptyRepoState.sessionTimeRemaining)
        val fromZero = repository.adjustSessionTime(900)
        assertEquals("Bypass from zero grants the requested duration", 900, fromZero.sessionTimeRemaining)
    }

    @Test
    fun testRecoverUncommittedTransactionsClearsPendingMarkerAndSanitizesCorruptState() = runBlocking {
        db.paymentDao().setMetadata(com.pisophone.kiosk.db.AppMetadata(PaymentRepository.KEY_PENDING_TX, "tx-ghost:300:5.0"))
        db.paymentDao().updateSessionState(
            PaidSessionState(
                id = 1,
                sessionTimeRemaining = -10,
                sessionExpiryDeadlineMs = -500L,
                lastSavedElapsedRealtime = 1000L,
                revision = 1L,
            ),
        )

        val repository = PaymentRepository(db = db, context = context, isEligible = { true })
        repository.recoverUncommittedTransactions()

        // Verify uncommitted pending tx marker is cleared
        val pendingMarker = db.paymentDao().getMetadata(PaymentRepository.KEY_PENDING_TX)
        assertTrue(pendingMarker.isNullOrEmpty())

        // Verify corrupt session state was safely reverted to 0
        val sanitizedState = repository.getSessionState()!!
        assertEquals("Negative remaining time must be sanitized to 0", 0, sanitizedState.sessionTimeRemaining)
        assertEquals("Negative deadline must be sanitized to 0L", 0L, sanitizedState.sessionExpiryDeadlineMs)
        assertEquals(2L, sanitizedState.revision)
    }

    // APP-02/APP-08: a coin event with no receipt must never be turned into a receipt (it would block the real credit as a duplicate).
    @Test
    fun testApp02OrphanCoinEventDoesNotBecomeAReceiptAndTheCoinIsStillCreditedOnce() = runBlocking {
        db.coinEventDao().insertEvent(
            com.pisophone.kiosk.db.CoinEvent(txId = "tx-orphan", secondsAdded = 300, source = "Piso Coin"),
        )
        val repository = PaymentRepository(db = db, context = context, isEligible = { true })
        repository.recoverUncommittedTransactions()

        assertEquals(null, db.paymentDao().getReceiptByTxId("tx-orphan"))
        assertEquals(PaymentResult.APPLIED, repository.creditPayment("tx-orphan", 300, 5.0))
        assertEquals(PaymentResult.ALREADY_APPLIED, repository.creditPayment("tx-orphan", 300, 5.0))
        assertEquals(5.0, db.paymentDao().getReceiptByTxId("tx-orphan")?.amount ?: 0.0, 0.001)
    }

    // APP-10: a UI callback that throws after the commit must not turn an APPLIED credit into FAILED.
    @Test
    fun testApp10ThrowingCallbackStillReturnsAppliedAndCreditsOnce() = runBlocking {
        var stateChangedCount = 0
        val repository = PaymentRepository(
            db = db,
            isEligible = { true },
            onPaymentApplied = { _, _, _, _ -> throw IllegalStateException("toast failed") },
            onSessionStateChanged = { stateChangedCount++ },
        )

        assertEquals(PaymentResult.APPLIED, repository.creditPayment("tx-cb", 300, 1.0))
        assertEquals("State listener still runs after a failing payment callback", 1, stateChangedCount)
        assertNotNull(db.paymentDao().getReceiptByTxId("tx-cb"))
        assertEquals(PaymentResult.ALREADY_APPLIED, repository.creditPayment("tx-cb", 300, 1.0))
    }

    // Paid time starts at Done: a coin put in while the phone is locked is held, with no deadline, until the clock is started.

    @Test
    fun testHeldCoinsAddUpWithoutStartingTheClock() = runBlocking {
        val repository = PaymentRepository(db = db, isEligible = { isEligibleState })

        assertEquals(PaymentResult.APPLIED, repository.creditPayment("tx-h1", 360, 1.0, holdClock = true))
        assertEquals(PaymentResult.APPLIED, repository.creditPayment("tx-h2", 360, 1.0, holdClock = true))

        val state = repository.getSessionState()!!
        assertEquals("Held time adds up", 720, state.sessionTimeRemaining)
        assertEquals("Held time has no deadline: the clock is not running", 0L, state.sessionExpiryDeadlineMs)
    }

    @Test
    fun testStartHeldClockStartsTheDeadlineOnceFromTheHeldTotal() = runBlocking {
        val repository = PaymentRepository(db = db, isEligible = { isEligibleState })
        repository.creditPayment("tx-s1", 360, 1.0, holdClock = true)
        repository.creditPayment("tx-s2", 120, 1.0, holdClock = true)

        val before = SystemClock.elapsedRealtime()
        val started = repository.startHeldClock()!!
        assertEquals(480, started.sessionTimeRemaining)
        assertTrue("Deadline is now plus the held seconds", started.sessionExpiryDeadlineMs >= before + 480_000L)

        assertEquals("A second start has nothing to start", null, repository.startHeldClock())
        assertEquals(started.sessionExpiryDeadlineMs, repository.getSessionState()!!.sessionExpiryDeadlineMs)
    }

    @Test
    fun testCoinAddedToRunningTimeExtendsItEvenWhenHoldIsAsked() = runBlocking {
        val repository = PaymentRepository(db = db, isEligible = { isEligibleState })
        repository.creditPayment("tx-r1", 300, 1.0)
        val running = repository.getSessionState()!!.sessionExpiryDeadlineMs
        assertTrue(running > 0L)

        repository.creditPayment("tx-r2", 60, 1.0, holdClock = true)

        assertEquals("Running time is extended, never frozen", running + 60_000L, repository.getSessionState()!!.sessionExpiryDeadlineMs)
    }

    @Test
    fun testNormalCreditKeepsHeldTime() = runBlocking {
        val repository = PaymentRepository(db = db, isEligible = { isEligibleState })
        repository.creditPayment("tx-n1", 360, 1.0, holdClock = true)

        val before = SystemClock.elapsedRealtime()
        repository.creditPayment("tx-n2", 120, 0.0)

        val state = repository.getSessionState()!!
        assertTrue("Held time is not lost when a credit starts the clock", state.sessionExpiryDeadlineMs >= before + 480_000L)
        assertEquals(480, state.sessionTimeRemaining)
    }

    @Test
    fun testCheckpointAndDeductKeepHeldTimeAccurate() = runBlocking {
        val repository = PaymentRepository(db = db, isEligible = { isEligibleState })
        repository.creditPayment("tx-c1", 600, 1.0, holdClock = true)

        repository.checkpointSession(repository.getSessionState()!!.revision)
        assertEquals("A checkpoint must not wipe held time", 600, repository.getSessionState()!!.sessionTimeRemaining)

        repository.deductTime(120)
        val state = repository.getSessionState()!!
        assertEquals("Admin deduction reduces held time", 480, state.sessionTimeRemaining)
        assertEquals(0L, state.sessionExpiryDeadlineMs)
    }

    @Test
    fun testAdminBypassNeverShrinksHeldTime() = runBlocking {
        val repository = PaymentRepository(db = db, isEligible = { isEligibleState })
        repository.creditPayment("tx-b1", 1800, 5.0, holdClock = true)

        val state = repository.adjustSessionTime(900)

        assertTrue("Bypass guarantees at least the held time", state.sessionTimeRemaining >= 1799)
    }
}
