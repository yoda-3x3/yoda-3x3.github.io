#!/usr/bin/env python3
"""
Raspberry Pi 5 ground station for the ESP32 TVC flight computer's LoRa telemetry downlink.

This is a GROUND-SIDE MONITOR ONLY. It never transmits anything to the rocket -- the ESP32
(flight_controller/tvc_controller.ino) flies and controls the gimbal autonomously whether or not
this script, the Pi5, or the radio link exist at all. Losing this link mid-flight loses telemetry,
nothing else.

Hardware: a Raspberry Pi 5 + an SX1276/77/78-class LoRa breakout (same family as the rocket's
module, e.g. "RA-02"/"RFM95") wired to the Pi5's hardware SPI0 header:
    LoRa module      Pi5 header (BCM numbering)
    VCC   -> 3.3V (pin 1)   -- 3.3V ONLY, these modules are not 5V tolerant
    GND   -> GND (pin 6)
    SCK   -> GPIO11 / SPI0 SCLK (pin 23)
    MISO  -> GPIO9  / SPI0 MISO (pin 21)
    MOSI  -> GPIO10 / SPI0 MOSI (pin 19)
    NSS   -> GPIO8  / SPI0 CE0  (pin 24)
    RST   -> GPIO25 (pin 22)
    DIO0  -> GPIO24 (pin 18)
Enable SPI first: `sudo raspi-config` -> Interface Options -> SPI -> enable (or
`sudo dtparam=on spi=on` in /boot/firmware/config.txt), then reboot.

LORA_FREQUENCY_HZ below MUST match the ESP32 firmware's LORA_FREQUENCY_HZ (915E6 US / 868E6 EU /
433E6 elsewhere) -- a mismatch looks like "no packets ever arrive", not an error.

Dependencies: `pip install spidev gpiozero lgpio` -- gpiozero with the lgpio backend is the pin
library that actually supports the Pi5's new RP1 GPIO chip; the classic RPi.GPIO package does not
reliably work on a Pi5, so don't substitute it here.

Usage: `python3 pi5_lora_ground_station.py [--log out.csv] [--freq 915e6]`
Logs every received packet to CSV and prints a live one-line telemetry readout to the terminal.
"""
import argparse
import csv
import struct
import sys
import time

import spidev
from gpiozero import DigitalOutputDevice, DigitalInputDevice

# ---- SX127x register map (just the registers this script needs) ----
REG_FIFO = 0x00
REG_OP_MODE = 0x01
REG_FRF_MSB = 0x06
REG_PA_CONFIG = 0x09
REG_FIFO_ADDR_PTR = 0x0D
REG_FIFO_RX_BASE_ADDR = 0x0F
REG_FIFO_RX_CURRENT_ADDR = 0x10
REG_IRQ_FLAGS = 0x12
REG_RX_NB_BYTES = 0x13
REG_PKT_SNR_VALUE = 0x19
REG_PKT_RSSI_VALUE = 0x1A
REG_MODEM_CONFIG_1 = 0x1D
REG_MODEM_CONFIG_2 = 0x1E
REG_PREAMBLE_MSB = 0x20
REG_PREAMBLE_LSB = 0x21
REG_MODEM_CONFIG_3 = 0x26
REG_DIO_MAPPING_1 = 0x40
REG_VERSION = 0x42

MODE_LONG_RANGE_MODE = 0x80
MODE_SLEEP = 0x00
MODE_STDBY = 0x01
MODE_RX_CONTINUOUS = 0x05

FXOSC = 32e6
FSTEP = FXOSC / (2 ** 19)

# Telemetry packet layout -- MUST match TelemetryPacket in tvc_controller.ino exactly
# (little-endian, packed): uint32 t_ms, uint8 phase, 5x float32.
TELEMETRY_FMT = "<IBfffff"
TELEMETRY_SIZE = struct.calcsize(TELEMETRY_FMT)
PHASE_NAMES = {0: "IDLE", 1: "ARMED", 2: "BURNOUT", 3: "SAFE"}


class SX127x:
    def __init__(self, spi_bus=0, spi_cs=0, nss_pin=8, rst_pin=25, dio0_pin=24, freq_hz=915e6):
        self.spi = spidev.SpiDev()
        self.spi.open(spi_bus, spi_cs)
        self.spi.max_speed_hz = 5_000_000
        self.spi.mode = 0
        self.nss = DigitalOutputDevice(nss_pin, initial_value=True)
        self.rst = DigitalOutputDevice(rst_pin)
        self.dio0 = DigitalInputDevice(dio0_pin)
        self.freq_hz = freq_hz
        self._reset()
        version = self._read(REG_VERSION)
        if version != 0x12:
            raise RuntimeError(
                f"SX127x not responding (REG_VERSION=0x{version:02x}, expected 0x12) -- "
                "check wiring, SPI is enabled, and the module is powered at 3.3V."
            )
        self._configure()

    def _reset(self):
        self.rst.off()
        time.sleep(0.01)
        self.rst.on()
        time.sleep(0.01)

    def _xfer(self, addr, value=0x00, write=False):
        self.nss.off()
        try:
            resp = self.spi.xfer2([(addr | 0x80) if write else (addr & 0x7F), value])
        finally:
            self.nss.on()
        return resp[1]

    def _read(self, addr):
        return self._xfer(addr, write=False)

    def _write(self, addr, value):
        self._xfer(addr, value, write=True)

    def _configure(self):
        self._write(REG_OP_MODE, MODE_LONG_RANGE_MODE | MODE_SLEEP)
        time.sleep(0.01)
        frf = int(self.freq_hz / FSTEP)
        self._write(REG_FRF_MSB, (frf >> 16) & 0xFF)
        self._write(REG_FRF_MSB + 1, (frf >> 8) & 0xFF)
        self._write(REG_FRF_MSB + 2, frf & 0xFF)
        # Bw=125kHz, Cr=4/5, explicit header -- matches the Arduino LoRa library's defaults, so
        # the ESP32 side doesn't need any non-default LoRa.setSignalBandwidth()/setCodingRate4() calls.
        self._write(REG_MODEM_CONFIG_1, 0x72)
        self._write(REG_MODEM_CONFIG_2, 0x74)  # SF7, CRC on
        self._write(REG_MODEM_CONFIG_3, 0x04)  # AGC on
        self._write(REG_PREAMBLE_MSB, 0x00)
        self._write(REG_PREAMBLE_LSB, 0x08)
        self._write(REG_FIFO_RX_BASE_ADDR, 0x00)
        self._write(REG_DIO_MAPPING_1, 0x00)  # DIO0 = RxDone
        self._write(REG_OP_MODE, MODE_LONG_RANGE_MODE | MODE_RX_CONTINUOUS)

    def receive(self, timeout_s=1.0):
        """Blocks up to timeout_s waiting for one packet; returns (payload_bytes, rssi_dbm) or None."""
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            if self.dio0.value:
                irq = self._read(REG_IRQ_FLAGS)
                self._write(REG_IRQ_FLAGS, 0xFF)  # clear all IRQ flags
                if irq & 0x20:  # PayloadCrcError
                    continue
                nb_bytes = self._read(REG_RX_NB_BYTES)
                cur_addr = self._read(REG_FIFO_RX_CURRENT_ADDR)
                self._write(REG_FIFO_ADDR_PTR, cur_addr)
                payload = bytes(self._read(REG_FIFO) for _ in range(nb_bytes))
                rssi = self._read(REG_PKT_RSSI_VALUE) - 157
                return payload, rssi
            time.sleep(0.005)
        return None


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--log", default="tvc_telemetry_log.csv", help="CSV log path")
    ap.add_argument("--freq", type=float, default=915e6, help="Must match the ESP32's LORA_FREQUENCY_HZ")
    ap.add_argument("--nss", type=int, default=8)
    ap.add_argument("--rst", type=int, default=25)
    ap.add_argument("--dio0", type=int, default=24)
    args = ap.parse_args()

    try:
        radio = SX127x(nss_pin=args.nss, rst_pin=args.rst, dio0_pin=args.dio0, freq_hz=args.freq)
    except RuntimeError as e:
        print(f"Ground station init failed: {e}", file=sys.stderr)
        sys.exit(1)

    print(f"Listening on {args.freq/1e6:.1f} MHz, logging to {args.log} (Ctrl+C to stop)")
    with open(args.log, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["t_ms", "phase", "pitch_deg", "yaw_deg", "pitch_defl_deg", "yaw_defl_deg", "az_g", "rssi_dbm"])
        f.flush()
        try:
            while True:
                result = radio.receive(timeout_s=1.0)
                if result is None:
                    continue
                payload, rssi = result
                if len(payload) != TELEMETRY_SIZE:
                    print(f"  (dropped {len(payload)}-byte packet, expected {TELEMETRY_SIZE})")
                    continue
                t_ms, phase, pitch, yaw, pitch_defl, yaw_defl, az = struct.unpack(TELEMETRY_FMT, payload)
                w.writerow([t_ms, phase, f"{pitch:.2f}", f"{yaw:.2f}", f"{pitch_defl:.2f}", f"{yaw_defl:.2f}", f"{az:.2f}", rssi])
                f.flush()
                print(
                    f"t={t_ms/1000:7.2f}s  {PHASE_NAMES.get(phase, phase):8s}  "
                    f"pitch={pitch:6.1f}deg  yaw={yaw:6.1f}deg  "
                    f"defl=({pitch_defl:+5.1f},{yaw_defl:+5.1f})deg  az={az:5.2f}g  rssi={rssi}dBm"
                )
        except KeyboardInterrupt:
            print("\nStopped.")


if __name__ == "__main__":
    main()
