#!/usr/bin/env python3
"""UDP relay that simulates WiFi between an SRT caller and listener. Used by test.sh.

usage: lossy.py <listen_port> <target_port> <random_loss 0..1> <blackout_s> <period_s>
                [--delay MS] [--jitter MS] [--bursts PER_S] [--seed N]

Random loss applies to every packet. A blackout drops everything in both directions
for <blackout_s> out of every <period_s>, starting 2 s in. period 0 disables blackouts.
--delay/--jitter: one-way delay of MS +- jitter (uniform) in each direction, so the round
  trip is not zero, which would flatter SRT. Order within a direction is kept (a packet
  never overtakes an earlier one), as on WiFi where jitter comes from queueing.
--bursts: short blackouts of 30 to 80 ms in both directions at random moments, this many
  per second on average, starting 1 s in.
Every random choice comes from --seed (default 1). Which packets fall into a loss still
depends on timing, so two runs are alike but not identical.
"""
import argparse
import heapq
import random
import select
import socket
import time

ap = argparse.ArgumentParser()
ap.add_argument("listen_port", type=int)
ap.add_argument("target_port", type=int)
ap.add_argument("rand_loss", type=float)
ap.add_argument("blackout", type=float)
ap.add_argument("period", type=float)
ap.add_argument("--delay", type=float, default=0)
ap.add_argument("--jitter", type=float, default=0)
ap.add_argument("--bursts", type=float, default=0)
ap.add_argument("--seed", type=int, default=1)
o = ap.parse_args()

a = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
b = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
for s in a, b:  # a slow moment in this script must not look like WiFi loss
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
a.bind(("127.0.0.1", o.listen_port))
target = ("127.0.0.1", o.target_port)
caller = t0 = None
loss_rng, jit_rng = random.Random(o.seed), random.Random(o.seed + 1)

# Burst blackouts as (start, end) in seconds, a Poisson process from the seed.
bursts, t = [], 1.0
burst_rng = random.Random(o.seed + 2)
while o.bursts and t < 3600:
    t += burst_rng.expovariate(o.bursts)
    d = burst_rng.uniform(0.030, 0.080)
    bursts.append((t, t + d))
    t += d
bi = 0

queue = []  # (due, seq, socket, data, addr)
seq = 0
last_due = {}  # per direction, so order is kept


def dropped(t):
    global bi
    if o.period and t > 2 and t % o.period < o.blackout:
        return True
    while bi < len(bursts) and bursts[bi][1] < t:
        bi += 1
    if bi < len(bursts) and bursts[bi][0] <= t:
        return True
    return loss_rng.random() < o.rand_loss


idle_since = time.monotonic()
while True:
    now = time.monotonic()
    while queue and queue[0][0] <= now:
        _, _, s, data, addr = heapq.heappop(queue)
        s.sendto(data, addr)
    timeout = max(0.0, queue[0][0] - now) if queue else 1.0
    ready, _, _ = select.select([a, b], [], [], timeout)
    now = time.monotonic()
    if not ready:
        if not queue and now - idle_since > 5:
            if caller:
                break  # stream finished
        continue
    idle_since = now
    for s in ready:
        try:
            data, addr = s.recvfrom(2048)
        except ConnectionResetError:  # Windows reports a closed peer this way
            continue
        if t0 is None:
            t0 = now
        if s is a:
            caller = addr
            out, dest = b, target
        elif caller:
            out, dest = a, caller
        else:
            continue
        if dropped(now - t0):
            continue
        if not o.delay and not o.jitter:
            out.sendto(data, dest)
            continue
        due = now + (o.delay + jit_rng.uniform(-o.jitter, o.jitter)) / 1000
        due = max(due, last_due.get(s, 0))
        last_due[s] = due
        seq += 1
        heapq.heappush(queue, (due, seq, out, data, dest))
