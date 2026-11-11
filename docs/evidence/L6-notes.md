# L6 network framework - notes on the baseline

The numbers in `L6-network-baseline.md` are produced by
`scripts/net_bench.py` and re-checked by `scripts/verify_l6_network.sh`.

## What is actually measured

    host python socket
      -> QEMU slirp (user networking)
        -> virtio-net-pci (guest driver)
          -> kernel TCP/UDP stack
            -> kernel echo service on port 7
          <- back through the same path

This is the whole stack, not a loopback shortcut: the frames leave the guest
driver and come back through the emulated NIC.

## Why the RTT sits at ~20 ms

`p50 = 20.05 ms`, `p95 = 20.29 ms` - an almost constant value independent of
payload size (`64 B` and `512 B` measure the same).  That is one timer tick:
the idle loop ends with `sti; hlt`, so the kernel only re-enters `net_poll()`
when the next interrupt arrives.  Every round trip therefore costs about one
tick regardless of how fast the guest could process the packet.

Consequences for throughput: with a poll cadence of one tick, the sustained
rate is bounded by (usable window) / (tick period).  The measured
0.07-0.09 MiB/s is consistent with that model, not with a lost-packet problem
(UDP shows 0% loss and the same RTT).

## What would move the numbers

1. take the NIC receive interrupt (or poll the RX ring in a tight loop while a
   socket has data pending), instead of relying on the idle-loop cadence;
2. skip `hlt` while any TCP socket is in ESTABLISHED with a non-empty queue.

Both are performance work; the framework above is what makes the effect
measurable in the first place, and it will show the improvement directly
because the JSON baseline is diffable.
