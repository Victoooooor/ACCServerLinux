// SPDX-License-Identifier: Apache-2.0
//
// acc-memreclaim — write one byte count to a pre-bind-mounted
// cgroup-v2 memory.reclaim file and exit.
//
// Hardening posture (paired with the controller spec builder in
// service.cpp):
//   - scratch base, no shell, no libc; single static binary
//   - container runs as root with cap_drop ALL + cap_add DAC_OVERRIDE
//     (DAC_OVERRIDE is the narrow cap that lets root bypass DAC checks
//     on the bind-mounted /r file — kernel still owns the
//     memory.reclaim handler, we just need write access to one file)
//   - read-only rootfs, no /proc, no /dev, network=none
//   - single file bind: /sys/fs/cgroup/.../memory.reclaim -> /r:rw
//     (NOT /sys/fs/cgroup wholesale)
//   - lifetime bounded by kernel reclaim duration (~10-50 ms)
//   - autoRemove + no-new-privileges
//   - pids=8, mem=16M, cpu=0.1
//
// Why we only write to /r and not enumerate cgroups or open arbitrary
// paths: the binary has no file-system access beyond the single bind.
// readonly rootfs blocks writes; network=none blocks exfil. A binary
// compromise can at most spam the kernel reclaim path on this one
// container, which is exactly what the caller is asking it to do.
//
// Semantics:
//   * BYTES env (decimal) — bytes to attempt to reclaim. Default
//     9223372036854775807 (max int64) → kernel reclaims everything
//     reclaimable from the cgroup, returning -EAGAIN when nothing
//     more is available. We treat EAGAIN as success.
//   * Exits 0 on success (full reclaim OR EAGAIN-after-partial).
//   * Exits 1 on env parse failure, 2 on open failure, 3 on
//     non-EAGAIN write failure.
//
// Why raw `syscall.Write` and not `os.File.WriteString`:
//   Go's `*os.File` wraps writes through the runtime poller. On EAGAIN
//   from a regular file (which is what cgroup sysfs files report as),
//   the poller calls `waitWrite()` and blocks waiting for EPOLLOUT —
//   which kernfs files NEVER signal. The goroutine parks forever,
//   the kernel reclaim has already happened, but the binary cannot
//   exit. Bypassing the poller via raw syscall.Write makes EAGAIN
//   bubble up immediately, which is what we want here: "you asked for
//   more than is reclaimable, kernel did what it could, return".

package main

import (
	"fmt"
	"os"
	"strconv"
	"syscall"
)

func main() {
	raw := os.Getenv("BYTES")
	if raw == "" {
		// Reclaim everything the kernel is willing to give us.
		raw = "9223372036854775807"
	}
	if _, err := strconv.ParseUint(raw, 10, 64); err != nil {
		fmt.Fprintln(os.Stderr, "BYTES env: positive integer required, got", raw)
		os.Exit(1)
	}

	// O_WRONLY without O_NONBLOCK — the cgroup write handler is
	// synchronous; we want it to complete the reclaim cycle and either
	// return success (nbytes) or EAGAIN (partial reclaim exhausted).
	fd, err := syscall.Open("/r", syscall.O_WRONLY, 0)
	if err != nil {
		fmt.Fprintln(os.Stderr, "open /r:", err)
		os.Exit(2)
	}
	defer syscall.Close(fd)

	if _, err := syscall.Write(fd, []byte(raw)); err != nil {
		// EAGAIN means the kernel reclaimed less than requested —
		// expected on the "reclaim everything" path once the cgroup
		// hits its floor. Treat as success.
		if err == syscall.EAGAIN {
			return
		}
		fmt.Fprintln(os.Stderr, "write /r:", err)
		os.Exit(3)
	}
}
