import asyncio
import logging
import struct
import errno
import os
import termios
import tty

from dbus_next.aio import MessageBus
from dbus_next.constants import BusType, PropertyAccess
from dbus_next.service import ServiceInterface, method, dbus_property
from dbus_next import Variant


# ---------------------------------------------------------------------------
# Configuration
# ---------------------------------------------------------------------------

DEVICE_NAME = "MWatch"

SERVICE_UUID = "12345678-1234-5678-1234-56789abcdef0"
RX_UUID = "87654321-4321-8765-4321-876543210987"
TX_UUID = "87654321-4321-8765-4321-876543210988"

ADAPTER_PATH = "/org/bluez/hci0"
APP_PATH = "/org/example/mwwatch"
SERVICE_PATH = APP_PATH + "/service0"
RX_PATH = SERVICE_PATH + "/char0"
TX_PATH = SERVICE_PATH + "/char1"
ADVERTISEMENT_PATH = "/org/example/mwwatch/advertisement0"

BLUEZ = "org.bluez"

SERIAL_PORT = "/tmp/mw_python"

SERIAL_MAGIC = 0x7E
SERIAL_MAX_PAYLOAD = 512
MAX_TX_BUFFER_BYTES = 16 * 1024

# ---------------------------------------------------------------------------
# Logging
# ---------------------------------------------------------------------------

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [%(levelname)s] %(message)s",
)

logger = logging.getLogger("mw-watch-bridge")

# ---------------------------------------------------------------------------
# Serial -> BLE background reader
# ---------------------------------------------------------------------------

class AsyncSerialBridge:
    def __init__(self, loop: asyncio.AbstractEventLoop, port: str, on_frame, on_closed):
        self.loop = loop
        self.port = port
        self.on_frame = on_frame
        self.on_closed = on_closed
        self.parser = SerialFrameParser()
        self.tx_buf = bytearray()
        self.writer_registered = False
        self.fd: int | None = None

    def open(self):
        fd = os.open(self.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            tty.setraw(fd, termios.TCSANOW)
        except termios.error:
            pass
        self.fd = fd
        self.loop.add_reader(fd, self._on_readable)
        logger.info("Opened serial port: %s", self.port)

    def send_frame(self, payload: bytes):
        if self.fd is None:
            return
        try:
            frame = build_serial_frame(payload)
        except ValueError as e:
            logger.warning("%s", e)
            return

        if len(self.tx_buf) + len(frame) > MAX_TX_BUFFER_BYTES:
            logger.warning("Serial TX buffer full; dropping %dB frame", len(payload))
            return

        self.tx_buf.extend(frame)
        if not self.writer_registered:
            self._flush_tx()

    def _flush_tx(self):
        if self.fd is None:
            return
        while self.tx_buf:
            try:
                written = os.write(self.fd, self.tx_buf)
                if written <= 0:
                    break
                del self.tx_buf[:written]
            except BlockingIOError:
                break
            except OSError as e:
                logger.warning("Serial write error: %s", e)
                self.close()
                self.on_closed()
                return

        if self.tx_buf and not self.writer_registered:
            self.loop.add_writer(self.fd, self._flush_tx)
            self.writer_registered = True
        elif not self.tx_buf and self.writer_registered:
            self.loop.remove_writer(self.fd)
            self.writer_registered = False

    def _on_readable(self):
        if self.fd is None:
            return
        while True:
            try:
                chunk = os.read(self.fd, 4096)
            except BlockingIOError:
                return
            except OSError as e:
                if e.errno in (errno.EAGAIN, errno.EWOULDBLOCK):
                    return
                logger.warning("Serial read error: %s", e)
                self.close()
                self.on_closed()
                return

            if not chunk:
                logger.warning("Serial port EOF")
                self.close()
                self.on_closed()
                return

            for payload in self.parser.feed(chunk):
                self.on_frame(payload)

    def close(self):
        if self.fd is None:
            return
        fd = self.fd
        self.fd = None
        self.loop.remove_reader(fd)
        if self.writer_registered:
            self.loop.remove_writer(fd)
            self.writer_registered = False
        self.tx_buf.clear()
        os.close(fd)

# ---------------------------------------------------------------------------
# Serial framing
# ---------------------------------------------------------------------------

def build_serial_frame(payload: bytes) -> bytes:
    if not payload or len(payload) > SERIAL_MAX_PAYLOAD:
        raise ValueError(f"Invalid serial payload length: {len(payload)}")

    return bytes([SERIAL_MAGIC,]) + struct.pack("<H", len(payload)) + payload

class SerialFrameParser:
    def __init__(self):
        self.buffer = bytearray()

    def feed(self, data: bytes) -> list[bytes]:
        self.buffer.extend(data)
        frames: list[bytes] = []

        while True:
            magic_pos = self.buffer.find(SERIAL_MAGIC)
            if magic_pos < 0:
                self.buffer.clear()
                break

            if magic_pos > 0:
                del self.buffer[:magic_pos]

            if len(self.buffer) < 3:
                break

            payload_len = struct.unpack_from("<H", self.buffer, 1)[0]

            if payload_len == 0 or payload_len > SERIAL_MAX_PAYLOAD:
                logger.warning(
                    "Invalid serial frame length: %d",
                    payload_len,
                )
                del self.buffer[0]
                continue

            frame_len = 3 + payload_len

            if len(self.buffer) < frame_len:
                break

            payload = bytes(self.buffer[3:frame_len])
            frames.append(payload)
            del self.buffer[:frame_len]

        return frames


# ---------------------------------------------------------------------------
# D-Bus GATT application
# ---------------------------------------------------------------------------

class Application(ServiceInterface):
    def __init__(self):
        super().__init__("org.freedesktop.DBus.ObjectManager")

    @method()
    def GetManagedObjects(self) -> "a{oa{sa{sv}}}":
        return {
            SERVICE_PATH: {
                "org.bluez.GattService1": {
                    "UUID": Variant("s", SERVICE_UUID),
                    "Primary": Variant("b", True),
                    "Includes": Variant("ao", []),
                }
            },
            RX_PATH: {
                "org.bluez.GattCharacteristic1": {
                    "UUID": Variant("s", RX_UUID),
                    "Service": Variant("o", SERVICE_PATH),
                    "Flags": Variant("as", ["write", "write-without-response"]),
                }
            },
            TX_PATH: {
                "org.bluez.GattCharacteristic1": {
                    "UUID": Variant("s", TX_UUID),
                    "Service": Variant("o", SERVICE_PATH),
                    "Flags": Variant("as", ["notify"]),
                }
            },
        }


class WatchService(ServiceInterface):
    def __init__(self):
        super().__init__("org.bluez.GattService1")

    @dbus_property(access=PropertyAccess.READ)
    def UUID(self) -> "s":
        return SERVICE_UUID

    @dbus_property(access=PropertyAccess.READ)
    def Primary(self) -> "b":
        return True

    @dbus_property(access=PropertyAccess.READ)
    def Includes(self) -> "ao":
        return []


# ---------------------------------------------------------------------------
# RX characteristic: BLE -> Serial
# ---------------------------------------------------------------------------

class RXCharacteristic(ServiceInterface):
    def __init__(self, bridge: AsyncSerialBridge):
        super().__init__("org.bluez.GattCharacteristic1")
        self.bridge = bridge

    @dbus_property(access=PropertyAccess.READ)
    def UUID(self) -> "s":
        return RX_UUID

    @dbus_property(access=PropertyAccess.READ)
    def Service(self) -> "o":
        return SERVICE_PATH

    @dbus_property(access=PropertyAccess.READ)
    def Flags(self) -> "as":
        return ["write", "write-without-response"]

    @method()
    def WriteValue(self, value: "ay", options: "a{sv}"):
        data = bytes(value)
        logger.info(
            "BLE RX: %d bytes: %s",
            len(data),
            data.hex(" "),
        )
        self.bridge.send_frame(data)

# ---------------------------------------------------------------------------
# TX characteristic: Serial -> BLE
# ---------------------------------------------------------------------------

class TXCharacteristic(ServiceInterface):
    def __init__(self):
        super().__init__("org.bluez.GattCharacteristic1")

        self._value = b""
        self.notifying = False

    @dbus_property(access=PropertyAccess.READ)
    def UUID(self) -> "s":
        return TX_UUID

    @dbus_property(access=PropertyAccess.READ)
    def Service(self) -> "o":
        return SERVICE_PATH

    @dbus_property(access=PropertyAccess.READ)
    def Flags(self) -> "as":
        return ["notify"]

    @dbus_property(access=PropertyAccess.READ)
    def Value(self) -> "ay":
        return self._value

    @dbus_property(access=PropertyAccess.READ)
    def Notifying(self) -> "b":
        return self.notifying

    @method()
    def StartNotify(self):
        self.notifying = True
        logger.info("BLE notifications enabled")

    @method()
    def StopNotify(self):
        self.notifying = False
        logger.info("BLE notifications disabled")

    def send_notification(self, data: bytes):
        if not self.notifying:
            logger.debug("Skipping notification: no subscriber")
            return

        self._value = bytes(data)

        self.emit_properties_changed({
            "Value": self._value,
        })

        logger.info(
            "BLE TX: %d bytes: %s",
            len(self._value),
            self._value.hex(" "),
        )


# ---------------------------------------------------------------------------
# BLE advertisement
# ---------------------------------------------------------------------------

class WatchAdvertisement(ServiceInterface):
    def __init__(self):
        super().__init__("org.bluez.LEAdvertisement1")

    @dbus_property(access=PropertyAccess.READ)
    def Type(self) -> "s":
        return "peripheral"

    @dbus_property(access=PropertyAccess.READ)
    def ServiceUUIDs(self) -> "as":
        return [SERVICE_UUID]

    @dbus_property(access=PropertyAccess.READ)
    def LocalName(self) -> "s":
        return DEVICE_NAME

    @dbus_property(access=PropertyAccess.READ)
    def Includes(self) -> "as":
        return []

    @method()
    def Release(self):
        logger.info("Advertisement released")

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

async def main():
    bus = await MessageBus(bus_type=BusType.SYSTEM).connect()
    loop = asyncio.get_running_loop()
    stop_event = asyncio.Event()

    app = Application()
    service = WatchService()
    tx = TXCharacteristic()
    bridge = AsyncSerialBridge(
        loop=loop,
        port=SERIAL_PORT,
        on_frame=tx.send_notification,
        on_closed=stop_event.set,
    )
    bridge.open()
    rx = RXCharacteristic(bridge)
    advertisement = WatchAdvertisement()

    bus.export(APP_PATH, app)
    bus.export(SERVICE_PATH, service)
    bus.export(RX_PATH, rx)
    bus.export(TX_PATH, tx)
    bus.export(ADVERTISEMENT_PATH, advertisement)

    adapter = bus.get_proxy_object(
        BLUEZ,
        ADAPTER_PATH,
        await bus.introspect(BLUEZ, ADAPTER_PATH),
    )
    gatt_manager = adapter.get_interface("org.bluez.GattManager1")
    advertising_manager = adapter.get_interface("org.bluez.LEAdvertisingManager1")

    registered_app = False
    registered_advertisement = False

    try:
        await gatt_manager.call_register_application(
            APP_PATH,
            {},
        )
        registered_app = True

        logger.info("GATT application registered")

        await advertising_manager.call_register_advertisement(
            ADVERTISEMENT_PATH,
            {},
        )
        registered_advertisement = True

        logger.info("BLE advertisement registered")
        
        logger.info("BLE <-> Serial bridge running")
        await stop_event.wait()

    except asyncio.CancelledError:
        logger.info("Shutdown requested")

    finally:
        logger.info("Stopping BLE bridge...")
        bridge.close()

        if registered_advertisement:
            try:
                await advertising_manager.call_unregister_advertisement(
                    ADVERTISEMENT_PATH
                )
                logger.info("Advertisement unregistered")
            except Exception:
                logger.exception("Failed to unregister advertisement")

        if registered_app:
            try:
                await gatt_manager.call_unregister_application(
                    APP_PATH
                )
                logger.info("GATT application unregistered")
            except Exception:
                logger.exception("Failed to unregister GATT application")

        bus.disconnect()
        logger.info("BLE bridge stopped")


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
