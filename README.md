# pax-driver
pax usb driver module ttyPos

## Version
LinuxDriver_V317_20261212

## Changelog

### 2026.12.12

Hardened the Linux TTY and USB integration: corrected callback ABI signatures,
validated USB transfer lengths and completion errors, fixed endpoint discovery,
repaired `tty_port` and open/disconnect lifetimes, switched worker shutdown to
the kthread API, added SMP-safe state and transmit queue synchronization, and
decoded protocol fields as little-endian values. Removed the unrelated SLIP
module alias and documented the legacy USB transport.

### 2026.02.04 - replaced do_exit() with proper close to make driver more universal esp. on aarch64 and kernel >5.1. Fixed make path to make it more clear

<b>Change maintainer:</b> K.N. (0x64) &lt;committee.next+drivers@gmail.com&gt;
