# PAX USB transport protocol

This document records the protocol implemented by `ttyPos`. It is derived
from the legacy driver source. Values marked for verification must be checked
against `usbmon` captures from each supported hardware revision before the
transport is redesigned.

## Transport

The device exposes one bulk IN endpoint and one bulk OUT endpoint. Commands
are serialized: the host sends one request and reads one response before
sending the next request. USB transfers are split into chunks of at most 512
bytes.

All multi-byte wire values are little-endian.

## Packet header

Every request and response starts with a four-byte header:

| Offset | Size | Field |
| ---: | ---: | --- |
| 0 | 1 | Sequence number and, on legacy devices, checksum bits |
| 1 | 1 | Request type and, on legacy devices, checksum bits |
| 2 | 2 | Payload length, little-endian |

The payload immediately follows the header. The total packet size is therefore
`4 + length`. A response is invalid if fewer than four bytes were received, if
the declared length exceeds the allocated payload capacity, or if the complete
declared packet was not received.

## Commands

| Value | Name | Purpose |
| ---: | --- | --- |
| 0 | `WRITE_COMMAND` | Send TTY output to the device |
| 1 | `READ_COMMAND` | Fetch pending device output |
| 2 | `STATUS_COMMAND` | Read device buffer state |
| 3 | `RESET_COMMAND` | Reserved by the legacy implementation |
| 4 | `MAXDATA_COMMAND` | Query the maximum command payload |

`MAXDATA_COMMAND` returns one little-endian 16-bit value. The driver requires
the value to be at least two and caps it to its packet payload capacity.

`STATUS_COMMAND` returns four little-endian 32-bit values in this order:

1. transmit buffer size;
2. receive buffer size;
3. bytes waiting for the host to read;
4. bytes the device can currently receive.

## Integrity schemes

Devices with `bcdDevice < 0x0300` store checksum bits in the high nibbles of
the sequence and request-type bytes. Devices with `bcdDevice >= 0x0300` append
one XOR byte to the payload and include that byte in the header length.

The exact legacy checksum construction and the maximum response size for every
firmware revision must be confirmed from captures before changing the codec.

## Required captures

For every supported `bcdDevice` revision, retain captures for probe, open,
idle status polling, short and multi-transfer reads and writes, close, USB
reset, and unplug during an active transfer. These captures are the reference
for protocol tests and future migration to the `usb_serial` framework.
