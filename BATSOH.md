# RMX5200 battery telemetry experiment

This module exposes a separate read-only model under `/sys/kernel/batsoh`. It does not change the firmware, the original battery files, Android services, charging controls or the values read by existing applications. It creates no kernel hooks and performs no bind mounts.

The repository workflow `build.yml` accepts `target=batsoh`. It builds the external module with the phone's 6.12.69 kernel source commit `5fd39602326ec050bf53ae07528e1fe1ecefb531`, the configuration in `kconfig` and the arm64 release KMI from the same source. The DDK image supplies the compiler plus export and namespace information. The build verifies the input digests and symbol versions. The original workflow target stays available.

## Device test

On the tested RMX5200 kernel only, run `sh test_device.sh` as root from the extracted artifact. The test checks hashes, loads the model at 75%, exercises valid, invalid, expired and refreshed samples, prints the original SOH and removes the module. It refuses to replace an existing instance. Loading an external kernel module carries system stability risks.

The sample writer sends the model a frame of text from the original sysfs files every five seconds. It requires the device to expose real battery data on those paths. A frame older than 15 seconds causes reads to fail. The kernel queries the battery's power_supply capacity separately at read time. The test probes nine model attributes including the two uevent charge values and the sum of columns 4 and 5 in bcc_parms. Their observed relationship to QMAX is specific to this device and firmware.

The returned measurements are synthetic. They are suitable for exercising readers and checking consistency. The driver's own SOH remains authoritative.
