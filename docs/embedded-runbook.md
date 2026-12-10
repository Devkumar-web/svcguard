# AArch64 operator runbook

The two images boot the same kernel and application executables. The stable sensor has a fixed 1,000 ms deadline. The candidate learns a bounded adaptive deadline from the same 1,000 ms baseline. Both launch a 250 ms sensor and a process-only, memory-only key-value server. Only the sensor has a progress contract.

## Build and boot

Use a 64-bit Linux development host as an ordinary user. Install Python 3.11 or newer, curl, tar, xz, GNU make, GCC and G++, Bash, bc, rsync, cpio, file, patch, unzip, wget, Perl, awk, sed, gzip, bzip2, the usual Buildroot host prerequisites and qemu-system-aarch64. The reference cache uses CMake 3.31.10. Buildroot obtains and checks the remaining source archives. Internet access or a populated download cache is needed. Use a private, space-free build cache. The source and server checkout paths may contain spaces.

Run from the Svcguard project directory.

```sh
export SVCGUARD_KV_SRC="$HOME/Documents/ChatGPT/REDIS PROJECT"
export SVCGUARD_CACHE="$HOME/.cache/svcguard"
python3 packaging/buildroot/build-image.py --jobs 6
python3 packaging/buildroot/verify.py
python3 packaging/buildroot/qemu.py gate
python3 packaging/buildroot/qemu.py demo
```

The companion is the existing local C++17 project derived from James Smith’s [Build Your Own Redis with C/C++](https://build-your-own.org/redis/). It must contain its extended RESP2 implementation, build script, src and include directories. The image builder stages a private copy. It leaves the companion checkout alone. This demonstration uses loopback port 6380 with KV_DURABILITY=memory. Restarting the server loses its data. Review redistribution rights before sharing the image outside this project.

The external package pins Buildroot 2025.02.20, Linux 6.12.117 and Bootlin AArch64 glibc 2024.05-1. The builder locks the cache, verifies the Buildroot archive, forces archive hashes, stages both local projects, and stores their file digests. Use a fresh cache after board configuration changes. A failed build leaves the previous current link in place. Keep the kernel, both SquashFS images, both manifests, generated configs and release.json together. The additional filesystem check reads the two images without mounting them. It compares each deployed application, test helper, init hook and manifest with its recorded digest. These checks detect accidental changes. Keep the inventory in a trusted location because it is unsigned.

See the [Buildroot manual](https://buildroot.org/downloads/manual/manual.html) for host dependencies and the [QEMU virt documentation](https://www.qemu.org/docs/master/system/arm/virt.html) for the machine model. The runner uses Cortex-A53, two emulated CPUs, 256 MiB, TCG, virtio block and random devices, a read-only disk, serial console and no guest network adapter. It logs the full command, host and QEMU versions, guest kernel and identity for each boot. The test payload runs only with an explicit svcguard.test kernel argument. The reference image has no login prompt. For a normal boot, use the recorded command in the bundle directory with that argument removed.

## Inspect and repair

BusyBox init mounts /run as tmpfs. S60svcguard provisions /run/svcguard with mode 0700 for UID and GID 410, checks the manifest, and starts runsv in once mode. Its control files live on a separate root-owned tmpfs directory. The daemon and both services run as UID 410. The control socket is mode 0600. UID 411 is the test visitor. Workers sharing an identity must be trusted. The root filesystem is immutable. The seed directory is volatile and receives no credit across boots. This guest has a host-backed virtual random device.

The following commands are for an authorized maintenance console or an init hook on a debug build. They execute inside the guest.

```sh
/etc/init.d/S60svcguard status
setuidgid svcguard svcctl status sensor
setuidgid svcguard svcctl status kv
setuidgid svcguard svcctl events 0
setuidgid svcguard /usr/libexec/svcguard/sg-measure ping
```

Read the instance, generation and cause together. A setup stage and errno identify launch errors. A clean completion differs from signal_exit. A startup_timeout means readiness was missing. A watchdog_timeout means the monitored reader stopped making valid progress. If reap_overdue is set, keep the existing slot until the kernel reports exit. During a storm, an event GAP means earlier history has been overwritten. Preserve the available records and serial log. Requery status after any uncertain operator reply.

Repair the input or deployment first. Then use the applicable command and recheck the generation, progress and application probe.

```sh
setuidgid svcguard svcctl start sensor
setuidgid svcguard svcctl restart sensor
/etc/init.d/S60svcguard stop
/etc/init.d/S60svcguard start
```

Use start for a stopped or FAILED service. Restart replaces a running generation. A successful control reply only acknowledges intent. Check for increasing progress_sequence and use a real application response. The server reports process_only even when healthy. A manual stop expires when the daemon is relaunched. For configuration changes, validate the new manifest before packaging it and switch complete bundles in a maintenance window. A writable deployment should atomically rename a validated file in the same trusted directory and cleanly restart the daemon.

## Dirty shutdown and rollback

1. Preserve the serial log and any exported events. A leftover active marker or control socket blocks automatic recovery on that boot. Leave them intact. Never signal a PID copied from old evidence.
2. Reboot through the platform. A fresh tmpfs removes the old instance. Require a different boot ID and daemon instance, correct manifest digest, both expected services and successful application probes.
3. For a bad update, stop the candidate cleanly when possible. Select the complete previous bundle. Verify the inventory with `python3 packaging/buildroot/verify.py /path/to/bundle`, then use `python3 packaging/buildroot/qemu.py demo --bundle /path/to/bundle`. Confirm the fixed policy and the expected kernel and executable hashes. The gate automates stable boot, candidate crash, fresh candidate boot and stable rollback. Each boot uses a separate QEMU process.
4. The guest supervisor handles worker faults. Recovery of the supervisor itself belongs to the platform. The test exercises disposable emulated machines and an operator-selected rollback. Physical flash updates, bootloader slot switching, persistent storage recovery and power-loss tolerance need separate validation.

## Three-minute demonstration

* **First minute** — Run the demo above and open the printed result directory. The serial log shows the read-only root, tmpfs, distinct accounts, denied visitor requests, generation 1, a successful PING, and a manual sensor restart while the server keeps its PID.
* **Second minute** — In the same log find SG_TRIAL rows for blocked and forced. The columns are listed in bench/analyze.py. Follow each worker’s SG_EVENT records through term, optional kill, finished, attached and running. A replacement PID and verified sensor sample timestamp establish useful recovery. SG_PROBE rows are independent server responses.
* **Third minute** — Show the shutdown confirmation, the four gate transcripts, the recovery chart and the resource table. Explain why a tight deadline may restart a healthy slow reader, why a TERM-ignoring reader takes longer, and why the measurements apply to this guest.
