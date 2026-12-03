#!/usr/bin/env python3
"""The coin box's link is lost while a window closes: no coin is lost and none is credited twice.
  1. The router saw no coin because the link was down, but the box counted two: recovery credits them once the box answers.
  2. The router credited one coin, then lost the link before the box said it was idle, and the box counted one more: the
     acknowledgement waits for recovery, which credits the late coin first (an acknowledgement erases what the box holds)."""
import os, time
from harness import *

env = Env(offset=80, COIN_DRAIN_SECONDS="3", HYPER_TIERS="2:44")
MAC = "aa:bb:cc:00:00:01"
VOUCHER_MAC = "aa:bb:cc:00:00:02"
RECOVERY_MAC = "aa:bb:cc:00:00:03"


def minutes_of(mac):
    e = env.roll().get(mac)
    return int(e[5]) if e else 0


try:
    check(env.start(), "the portal starts")
    env.nds_client(MAC)

    # ---- 1. nothing seen, two coins on the box -------------------------------------------------------------------------------
    env.set_box(busy=False, coins_at=[0.5, 1.0], events=False, status_fail=True)
    a = Cust("127.0.0.1", port=env.PP, reset=True)
    a.wait_state("idle", 5)
    a.send({"t": "start", "plan": "hyper"})
    check(a.wait_state("armed", 10) is not None, "the window opens although status calls fail")
    a.wait_state("final", 25) or a.wait(lambda m: m.get("s") in ("empty", "idle"), 25)
    time.sleep(1)
    check(MAC not in env.roll(), "nothing is credited while the box cannot be asked")
    check(os.path.isdir(f"{env.data}/open") and os.listdir(f"{env.data}/open") != [], "the window is kept on flash for recovery (not closed as empty)")
    check(not any(l.startswith("ack ") for l in env.boxlines()), "and the box is not acknowledged")
    env.set_box(busy=False, coins_at=[0.5, 1.0], events=False)   # the link is back
    check(wait_until(lambda: minutes_of(MAC) > 0, 15), "recovery credits the two coins once the box answers: " + str(env.roll().get(MAC)))
    first = minutes_of(MAC)
    check(wait_until(lambda: os.listdir(f"{env.data}/open") == [], 10) and any(l.startswith("ack ") for l in env.boxlines()),
          "then acknowledges the box and forgets the window")
    time.sleep(3)
    check(minutes_of(MAC) == first, "and credits it only once")
    a.close()

    # ---- 2. one coin credited, one more counted by the box after the link dropped --------------------------------------------
    open(env.boxlog, "w").close()
    env.set_box(busy=False, coins_at=[0.5], events=True)
    b = Cust("127.0.0.1", port=env.PP, reset=True)
    b.wait_state("idle", 5)
    before = minutes_of(MAC)
    b.send({"t": "start", "plan": "hyper"})
    check(b.wait(lambda m: m.get("s") == "armed" and m.get("pulses", 0) >= 1, 10) is not None, "the first coin is seen")
    env.set_box(busy=False, coins_at=[0.5], events=True, drop_events=True, status_fail=True, extra=1)   # link lost (events too); the box counts one more
    fin = b.wait_state("final", 30)
    check(fin is not None and fin.get("pulses") == 1, f"the customer is credited the coin the router saw: {fin}")
    paid_one = minutes_of(MAC)
    check(paid_one > before, "and is online with it")
    check(not any(l.startswith("ack ") for l in env.boxlines()), "the box is NOT acknowledged while it never said it is idle")
    env.set_box(busy=False, coins_at=[0.5], events=True, extra=1)   # the link is back
    check(wait_until(lambda: any(l.startswith("ack ") for l in env.boxlines()), 15), "recovery acknowledges the box once it is idle")
    late = minutes_of(MAC)
    check(late - paid_one == 38, f"the late coin qualifies the whole window for its 44-minute tier ({paid_one} -> {late})")
    time.sleep(3)
    check(minutes_of(MAC) == late, "once")
    check("late coins" in env.log_text(), "and the log says so")
    b.close()

    # ---- 3. an incomplete voucher count stays open until all the coins can fund one voucher -----------------------------------------------
    open(env.boxlog, "w").close()
    env.nds_client(VOUCHER_MAC)
    env.set_box(busy=False, coins_at=[0.5], events=True)
    c = Cust("127.0.0.2", port=env.PP, reset=True)
    c.wait_state("idle", 5)
    c.send({"t": "start", "plan": "hyper", "mode": "voucher"})
    check(c.wait(lambda m: m.get("s") == "armed" and m.get("pulses", 0) == 1, 10) is not None, "the router saw one voucher coin")
    env.set_box(busy=False, coins_at=[0.5], events=True, drop_events=True, status_fail=True, extra=1)
    pending = c.wait_state("error", 25)
    check(pending is not None and pending.get("e") == "ACK_PENDING", f"the voucher awaits the final count: {pending}")
    batches = f"{env.data}/voucher_batches.txt"
    check(not os.path.exists(batches), "no partial voucher is issued")
    check(not any(l.startswith("ack ") for l in env.boxlines()), "no coins are acknowledged yet")
    env.set_box(busy=False, coins_at=[0.5], events=True, extra=1)
    check(wait_until(lambda: ",hyper,2,44,vbuy," in env.revenue(), 15), "both coins buy a single 44-minute voucher")
    final = c.wait_state("final", 10)
    check(final is not None and final.get("minutes") == 44 and "vcode" in final, f"the buyer receives the recovered voucher: {final}")
    check(wait_until(lambda: os.listdir(f"{env.data}/open") == [], 10), "recovery acknowledges the complete voucher payment")
    check(open(batches).read().count("\n") == 1 and env.revenue().count(",vbuy,") == 1, "one voucher and one revenue entry")
    c.close()

    # ---- 4. the ledger write fails after access was recorded; a restart finishes the sale before retrying ACK -----------------------------
    open(env.boxlog, "w").close()
    env.nds_client(RECOVERY_MAC)
    env.set_box(busy=False, coins_at=[0.3], ack_fail=True)
    revenue_path = f"{env.data}/revenue.csv"
    old_revenue = env.revenue()
    os.rename(revenue_path, revenue_path + ".saved")
    os.mkdir(revenue_path)

    d = Cust("127.0.0.3", port=env.PP, reset=True)
    d.wait_state("idle", 5)
    d.send({"t": "start", "plan": "hyper"})
    check(d.wait(lambda m: m.get("s") == "armed" and m.get("pulses", 0) == 1, 10) is not None, "the recovery test takes a coin")
    d.send({"t": "done"})
    failure = d.wait_state("error", 20)
    check(failure is not None and failure.get("e") == "ROLL_WRITE", f"the ledger failure holds the settlement: {failure}")
    check(os.path.isfile(f"{env.data}/payment.pending") and minutes_of(RECOVERY_MAC) == 6, "the journal and the first credit are on disk")
    check(not any(l.startswith("ack ") for l in env.boxlines()), "the box is still holding the payment")
    arms = sum(l.startswith("arm ") for l in env.boxlines())
    d.mark()
    d.send({"t": "start", "plan": "hyper"})
    check(d.wait(lambda m: m.get("e") == "ACK_PENDING", 10) is not None, "another sale waits while settlement is incomplete")
    check(sum(l.startswith("arm ") for l in env.boxlines()) == arms, "the incomplete settlement cannot be overtaken")
    env.stop()
    d.close()
    os.rmdir(revenue_path)
    os.rename(revenue_path + ".saved", revenue_path)
    check(env.start(), "the router restarts")
    check(wait_until(lambda: any(l.startswith("ack ") for l in env.boxlines()), 15), "recovery retries ACK after the repaired ledger write")
    row = env.revenue()[len(old_revenue):]
    check(row.count("\n") == 1 and ",hyper,1,6,new," in row and minutes_of(RECOVERY_MAC) == 6, "an ACK failure still leaves one credit and one revenue row")
    env.stop()
    env.set_box(busy=False, coins_at=[0.3])
    check(env.start(), "the router restarts again with ACK available")
    check(wait_until(lambda: os.listdir(f"{env.data}/open") == [], 15), "the box is acknowledged and the payment marker is cleared")
    check(env.revenue() == old_revenue + row and minutes_of(RECOVERY_MAC) == 6, "the retried ACK never reapplies the sale")
finally:
    env.close()
finish()
