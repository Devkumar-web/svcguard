# Svcguard AArch64 results

The 1,000 ms fixed watchdog met the two-second p95 target for a blocked reader. Adaptive recovery was faster here, with more unnecessary restarts during healthy bursts. Keep fixed as the reference default for this workload.

![Recovery and false restarts](recovery.svg)

## Recovery and healthy slowdowns

Each row covers 30 seeds per profile. Recovery is measured in milliseconds from injection to a verified replacement reading. Burst counts include repeat restarts of the same worker. Steady workers had zero watchdog restarts.

| T (ms) | Policy | Crash p95 | Blocked median | Blocked p95 | Forced p95 | Burst restarts | Burst worker-hours |
|---:|---|---:|---:|---:|---:|---:|---:|
| 500 | fixed | 376.9 | 750.3 | 881.4 | 2870.1 | 26 | 0.1150 |
| 500 | adaptive | 409.2 | 644.4 | 801.2 | 2747.1 | 32 | 0.1155 |
| 1000 | fixed | 405.7 | 1295.6 | 1381.4 | 3405.5 | 3 | 0.1159 |
| 1000 | adaptive | 422.8 | 737.0 | 898.2 | 2906.0 | 29 | 0.1159 |
| 2000 | fixed | 391.3 | 2250.7 | 2360.1 | 4374.5 | 0 | 0.1152 |
| 2000 | adaptive | 380.9 | 1265.9 | 1368.3 | 3369.4 | 2 | 0.1152 |

## Paired differences

Median adaptive minus fixed recovery in milliseconds, with approximate 95% paired bootstrap intervals. Negative values favor adaptive. The analysis uses 2,000 resamples and seed 410. Seeds share six-seed batches, so dependence can narrow these intervals. The p95 is the 29th ordered observation out of 30. Short healthy exposure limits extrapolation.

| T (ms) | Fault | Pairs | Median difference | 95% interval |
|---:|---|---:|---:|---|
| 1000 | crash | 30 | -6.1 | -11.8 to 10.5 |
| 1000 | blocked | 30 | -531.6 | -561.7 to -503.5 |
| 1000 | forced | 30 | -482.6 | -507.6 to -454.2 |
| 500 | crash | 30 | 3.8 | -0.8 to 9.4 |
| 500 | blocked | 30 | -148.8 | -161.6 to -119.8 |
| 500 | forced | 30 | -135.7 | -157.1 to -109.8 |
| 2000 | crash | 30 | -0.6 | -3.9 to 3.0 |
| 2000 | blocked | 30 | -1003.6 | -1015.7 to -982.7 |
| 2000 | forced | 30 | -986.5 | -1012.1 to -959.3 |

## Sibling and resources

The baseline had 0 failed PINGs in 4,676 attempts. Successful p95 was 7.66 ms.

The injection window had 0 failed PINGs in 2,981 attempts. Successful p95 was 7.91 ms.

| Workers | Seconds | First 60 s CPU | Overall CPU | Peak RSS (KiB) | RSS change (KiB) | FDs | Event loss |
|---:|---:|---:|---:|---:|---:|---|---:|
| 0 | 60.0 | 0.03% | 0.03% | 1432 | 0 | [12, 12] | 0 |
| 8 | 3600.0 | 1.02% | 0.99% | 1500 | 0 | [28, 28] | 0 |

CPU is daemon user plus system time as a percentage of one guest CPU. These are QEMU TCG measurements with two vCPUs and 256 MiB. Host scheduling and overlapping guest runs affect timings. The resource run aligns eight 250 ms readers. The fault study uses independent phases.

## Evidence

- [Soak](../results/phase7-soak-20261208T074140Z-du4dnzdp/)
- [Gate](../results/phase6-gate-20261208T023514Z-2klo0sr3/)
- [Demo](../results/phase6-demo-20261208T024519Z-__qsjrjg/)
- [Pilot](../results/phase7-pilot-20261208T023530Z-56mujb38/)
- [Study](../results/phase7-study-20261208T023611Z-2c0_lkws/)
- [Idle](../results/phase7-idle-20261208T024405Z-f36t2z94/)
- [Incomplete soak](../results/phase7-soak-20261208T023514Z-1b59yvm4/1-stable-soak.log)
