import sys
import queue
import struct
import threading
import time
import platform
from typing import Union
from enum import Enum, auto
import serial
import socket

from chameleon_utils import CR, CG, CC, CY, color_string
from chameleon_enum import Command, Status

ANDROID = "android" in platform.release()

# each thread is waiting for its data for 100 ms before looping again
THREAD_BLOCKING_TIMEOUT = 0.1

# TODO: client settings
DEBUG = False


class TransportType(Enum):
    NONE = auto()
    SERIAL = auto()
    SOCKET = auto()


class NotOpenException(Exception):
    """
    Chameleon err status
    """


class OpenFailException(Exception):
    """
    Chameleon open fail(serial port may be error)
    """


class CMDInvalidException(Exception):
    """
    CMD invalid(Unsupported)
    """


class Response:
    """
    Chameleon Response Data
    """

    def __init__(self, cmd, status, data=b"", parsed=None):
        self.cmd = cmd
        self.status = status
        self.data: bytes = data
        self.parsed = parsed


class ChameleonCom:
    """
    Chameleon device base class
    Communication and Data frame implemented
    """

    data_frame_sof = 0x11
    data_max_length = 4096
    commands = []

    def __init__(self):
        """
        Create a chameleon device instance
        """
        self.transport: Union[serial.Serial, socket.socket, None] = None
        self.transport_type = TransportType.NONE
        self.send_data_queue = queue.Queue()
        # commands waiting for a response, shared by the caller and the sub threads
        self.wait_response_map = {}
        self.wait_response_lock = threading.Lock()
        self.event_closing = threading.Event()

    def isOpen(self) -> bool:
        """
            Chameleon is connected and init.

        :return:
        """
        return self.transport is not None and (
            self.transport_type is TransportType.SOCKET or self.transport.is_open
        )

    def open(self, port) -> "ChameleonCom":
        """
            Open chameleon port to communication
            And init some variables

        :param port: com port, comXXX or ttyXXX
        :return:
        """
        if not self.isOpen():
            error = None
            try:
                # open serial port
                if port.startswith("tcp:"):
                    host, _, port = port[4:].partition(":")
                    if not host or not port:
                        sys.exit(color_string(CR, "Usage: tcp:127.0.0.1:4321"))
                    self.transport = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                    print("Connecting to", host, int(port))
                    self.transport.connect((host, int(port)))
                    self.transport_type = TransportType.SOCKET
                else:
                    if ANDROID:
                        sys.exit(
                            color_string(
                                CR,
                                "COM port is not supported on Android, make a USB-serial to TCP communication bridge",
                            )
                        )
                    self.transport = serial.Serial(port=port, baudrate=115200)
                    self.transport_type = TransportType.SERIAL
            except Exception as e:
                error = e
            finally:
                if error is not None:
                    raise OpenFailException(error)
            assert self.transport is not None
            assert self.transport_type is not TransportType.NONE
            if self.transport_type is TransportType.SERIAL:
                try:
                    self.transport.dtr = True  # must make dtr enable
                except Exception:
                    # not all serial support dtr, e.g. virtual serial over BLE
                    pass
                self.transport.timeout = THREAD_BLOCKING_TIMEOUT
            else:  # SOCKET
                self.transport.settimeout(THREAD_BLOCKING_TIMEOUT)
            # clear variable
            self.send_data_queue.queue.clear()
            with self.wait_response_lock:
                self.wait_response_map.clear()
            # Start a sub thread to process data
            self.event_closing.clear()
            threading.Thread(target=self.thread_data_receive).start()
            threading.Thread(target=self.thread_data_transfer).start()
            threading.Thread(target=self.thread_check_timeout).start()
        return self

    def check_open(self) -> None:
        """

        :return:
        """
        if not self.isOpen():
            raise NotOpenException("Please call open() function to start device.")

    @staticmethod
    def lrc_calc(array: Union[bytearray, bytes]) -> int:
        """
            Calc lrc and auto cut byte.

        :param array: value array
        :return: u8 result
        """
        return -sum(array) & 0xFF

    def close(self):
        """
            Close chameleon and clear variable.

        :return:
        """
        self.event_closing.set()
        try:
            assert self.transport is not None
            if self.transport_type is TransportType.SOCKET:
                self.transport.shutdown()
            self.transport.close()
        except Exception:
            pass
        finally:
            self.transport = None
        with self.wait_response_lock:
            self.wait_response_map.clear()
        self.send_data_queue.queue.clear()

    def thread_data_receive(self):
        """
            Sub thread to receive data from chameleon device.

        :return:
        """
        data_buffer = bytearray()

        while self.isOpen():
            # receive
            assert self.transport_type is not TransportType.NONE
            if self.transport_type is TransportType.SERIAL:
                try:
                    assert isinstance(self.transport, serial.Serial)
                    # block for the first byte, then take all that is available
                    data_buffer += self.transport.read(self.transport.in_waiting or 1)
                except Exception as e:
                    if not self.event_closing.is_set():
                        print(f"Serial Error {e}, thread for receiver exit.")
                    self.close()
                    break
            else:  # SOCKET
                try:
                    data_buffer += self.transport.recv(1024)
                except socket.timeout:
                    continue
                except OSError:
                    print(color_string(CR, "socket closed"))
                    self.transport = None
                    break

            self.process_data_buffer(data_buffer)

    def process_data_buffer(self, data_buffer: bytearray):
        """
            Remove all complete frames from the buffer and dispatch their responses.
            An incomplete frame stays in the buffer until more data arrives.

        :param data_buffer: received bytes, modified in place
        :return:
        """
        head_length = struct.calcsize("!BBHHHB")
        while len(data_buffer) > 0:
            if data_buffer[0] != self.data_frame_sof:
                print("Data frame no sof byte.")
                del data_buffer[0]
                continue
            if len(data_buffer) < 2:
                return
            if data_buffer[1] != self.lrc_calc(data_buffer[:1]):
                print("Data frame sof lrc error.")
                del data_buffer[:2]
                continue
            if len(data_buffer) < head_length:
                return
            _, _, data_cmd, data_status, data_length, head_lrc = struct.unpack_from(
                "!BBHHHB", data_buffer
            )
            if head_lrc != self.lrc_calc(data_buffer[: head_length - 1]):
                print("Data frame head lrc error.")
                del data_buffer[:head_length]
                continue
            if data_length > self.data_max_length:
                print("Data frame data length larger than max.")
                del data_buffer[:head_length]
                continue
            data_end = head_length + data_length
            if len(data_buffer) <= data_end:
                return
            lrc_ok = data_buffer[data_end] == self.lrc_calc(data_buffer[:data_end])
            data_response = bytes(data_buffer[head_length:data_end])
            del data_buffer[: data_end + 1]
            if lrc_ok:
                self.process_response(data_cmd, data_status, data_response)
            else:
                print("Data frame global lrc error.")

    def process_response(self, data_cmd: int, data_status: int, data_response: bytes):
        """
            Hand a received response to the command waiting for it.

        :return:
        """
        if DEBUG:
            try:
                command = Command(data_cmd)
                command_string = f"{data_cmd} {command.name}"
            except ValueError:
                command_string = f"{data_cmd} (unknown)"
            try:
                status_string = str(Status(data_status))
                if data_status == Status.SUCCESS:
                    status_string = color_string((CG, status_string.ljust(30)))
                else:
                    status_string = color_string((CR, status_string.ljust(30)))
            except ValueError:
                status_string = f"{data_status:30x}"
                response = data_response.hex() if data_response is not None else ""
                print(
                    f"<={color_string((CC, command_string.ljust(40)), (CR, status_string), (CY, response))}"
                )
        with self.wait_response_lock:
            task = self.wait_response_map.pop(data_cmd, None)
        if task is None:
            print(f"No task wait process: ${data_cmd}")
        elif task["callback"] is not None:
            task["callback"](data_cmd, data_status, data_response)

    def thread_data_transfer(self):
        """
            Sub thread to transfer data to chameleon device.

        :return:
        """
        while self.isOpen():
            # get a task from queue(if exists)
            try:
                task = self.send_data_queue.get(
                    block=True, timeout=THREAD_BLOCKING_TIMEOUT
                )
            except queue.Empty:
                continue
            task_cmd = task["cmd"]
            task_close = task["close"]
            # register to wait map, the timeout starts now
            with self.wait_response_lock:
                self.wait_response_map[task_cmd] = {
                    "callback": task.get("callback"),
                    "end_time": time.monotonic() + task["timeout"],
                }
            assert self.transport_type is not TransportType.NONE
            if self.transport_type == TransportType.SERIAL:
                try:
                    assert self.transport is not None
                    # send to device
                    self.transport.write(task["frame"])
                except Exception as e:
                    # the response, and then close(), can come before write() returns
                    if not self.event_closing.is_set():
                        print(f"Serial Error {e}, thread for transfer exit.")
                    self.close()
                    break
            else:  # SOCKET
                try:
                    assert self.transport is not None
                    self.transport.sendall(task["frame"])
                except OSError as e:
                    self.transport = None
                    print(f"Socket error {e}, thread for transfer exit.")
                    self.close()
                    break
            # update queue status
            self.send_data_queue.task_done()
            # disconnect if DFU command has been sent
            if task_close:
                self.close()

    def thread_check_timeout(self):
        """
            Check task timeout.

        :return:
        """
        while self.isOpen():
            now = time.monotonic()
            with self.wait_response_lock:
                expired = [
                    (task_cmd, task["callback"])
                    for task_cmd, task in self.wait_response_map.items()
                    if now > task["end_time"]
                ]
                for task_cmd, _ in expired:
                    del self.wait_response_map[task_cmd]
            for task_cmd, callback in expired:
                if callback is not None:
                    # no status and no data means timeout
                    callback(task_cmd, None, None)
            time.sleep(THREAD_BLOCKING_TIMEOUT)

    def make_data_frame_bytes(
        self, cmd: int, data: Union[bytes, None] = None, status: int = 0
    ) -> bytes:
        """
            Make data frame

        :return: frame
        """
        if data is None:
            data = b""
        frame = bytearray(
            struct.pack(
                f"!BBHHHB{len(data)}sB",
                self.data_frame_sof,
                0x00,
                cmd,
                status,
                len(data),
                0x00,
                data,
                0x00,
            )
        )
        # lrc1
        frame[struct.calcsize("!B")] = self.lrc_calc(frame[: struct.calcsize("!B")])
        # lrc2
        frame[struct.calcsize("!BBHHH")] = self.lrc_calc(
            frame[: struct.calcsize("!BBHHH")]
        )
        # lrc3
        frame[struct.calcsize(f"!BBHHHB{len(data)}s")] = self.lrc_calc(
            frame[: struct.calcsize(f"!BBHHHB{len(data)}s")]
        )
        return bytes(frame)

    def send_cmd_auto(
        self,
        cmd: int,
        data: Union[bytes, None] = None,
        status: int = 0,
        callback=None,
        timeout: int = 3,
        close: bool = False,
    ):
        """
            Send cmd to device

        :param cmd: cmd
        :param data: bytes data (optional)
        :param status: status (optional)
        :param callback: call on response, or with status and data None on timeout
        :param timeout: wait response timeout
        :param close: close connection after executing
        :return:
        """
        self.check_open()
        # delete old task
        with self.wait_response_lock:
            self.wait_response_map.pop(cmd, None)
        # make data frame
        if DEBUG:
            try:
                command = Command(cmd)
                command_name = f"{command.name}"
            except ValueError:
                command_name = "(UNKNOWN)"
            cmd_string = (
                f"{cmd:4} {command_name}{f'[{status:04x}]' if status != 0 else ''}"
            )
            hexdata = data.hex() if data is not None else ""
            print(f"<={color_string((CC, cmd_string.ljust(40)), (CY, hexdata))}")
        data_frame = self.make_data_frame_bytes(cmd, data, status)
        task = {"cmd": cmd, "frame": data_frame, "timeout": timeout, "close": close}
        if callable(callback):
            task["callback"] = callback
        self.send_data_queue.put(task)

    def send_cmd_sync(
        self,
        cmd: int,
        data: Union[bytes, None] = None,
        status: int = 0,
        timeout: int = 3,
    ) -> Response:
        """
            Send cmd to device, and block receive data.

        :param cmd: cmd
        :param data: bytes data (optional)
        :param status: status (optional)
        :param timeout: wait response timeout
        :return: response data
        """
        if len(self.commands):
            # check if chameleon can understand this command
            if cmd not in self.commands:
                raise CMDInvalidException(
                    f"This device doesn't declare that it can support this command: {cmd}.\n"
                    f"Make sure firmware is up to date and matches client"
                )
        # the receive thread or the timeout thread puts the result here
        responses: queue.SimpleQueue[Response] = queue.SimpleQueue()
        self.send_cmd_auto(
            cmd, data, status, lambda *result: responses.put(Response(*result)), timeout
        )
        # The timeout thread loses this command if another thread sends the same one, or
        # if the connection closes and opens again within one step of the wait below.
        # The extra second is for a command that waits to be sent.
        end_time = time.monotonic() + timeout + 10 * THREAD_BLOCKING_TIMEOUT
        while True:
            try:
                # Wait in short steps: Windows only handles Ctrl-C between them,
                # and nothing is put if the connection closes.
                data_response = responses.get(timeout=THREAD_BLOCKING_TIMEOUT)
                break
            except queue.Empty:
                if not self.isOpen():
                    raise NotOpenException(
                        f"Connection closed while waiting for CMD {cmd}"
                    ) from None
                if time.monotonic() > end_time:
                    raise TimeoutError(f"CMD {cmd} exec timeout") from None
        if data_response.status is None:
            raise TimeoutError(f"CMD {cmd} exec timeout")
        if data_response.status == Status.INVALID_CMD:
            raise CMDInvalidException(f"Device unsupported cmd: {cmd}")
        return data_response


if __name__ == "__main__":
    try:
        cml = ChameleonCom().open("com19")
    except OpenFailException:
        cml = ChameleonCom().open("/dev/ttyACM0")
    resp = cml.send_cmd_sync(0x03E8, None, 0)
    print(resp.status)
    print(resp.data)
    cml.close()
