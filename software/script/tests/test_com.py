#!/usr/bin/env python3
"""ChameleonCom against a fake device, on a pseudo terminal and on a TCP socket."""

import contextlib
import os
import queue
import socket
import struct
import sys
import threading
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from chameleon_com import ChameleonCom, NotOpenException  # noqa: E402

CMD = 1000
OTHER_CMD = 1001
SUCCESS = 0x68


def frame(cmd, data=b"", status=SUCCESS):
    return ChameleonCom().make_data_frame_bytes(cmd, data, status)


class FakeDevice:
    """Passes each command to `reply(cmd, data)` and writes the chunks it returns."""

    port: str

    def __init__(self, reply):
        self.reply = reply
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def read(self, length) -> bytes:
        raise NotImplementedError

    def write(self, data):
        raise NotImplementedError

    def close(self):
        raise NotImplementedError

    def read_exactly(self, length):
        data = b""
        while len(data) < length:
            chunk = self.read(length - len(data))
            if not chunk:
                raise EOFError
            data += chunk
        return data

    def run(self):
        try:
            while True:
                _, _, cmd, _, length, _ = struct.unpack("!BBHHHB", self.read_exactly(9))
                data = self.read_exactly(length + 1)[:-1]
                for index, chunk in enumerate(self.reply(cmd, data)):
                    if index > 0:
                        # Lets the client read the previous chunk on its own.
                        # The result must be the same if it does not.
                        time.sleep(0.005)
                    self.write(chunk)
        except (EOFError, OSError):
            pass


class PtyDevice(FakeDevice):
    def __init__(self, reply):
        import tty

        self.master, self.slave = os.openpty()
        tty.setraw(self.slave)
        self.port = os.ttyname(self.slave)
        super().__init__(reply)

    def read(self, length):
        return os.read(self.master, length)

    def write(self, data):
        while data:
            data = data[os.write(self.master, data) :]

    def close(self):
        # With no slave open, the read in the thread fails. Wait for that:
        # the next test can get the same file descriptor number.
        os.close(self.slave)
        self.thread.join(10)
        os.close(self.master)


class TcpDevice(FakeDevice):
    def __init__(self, reply):
        self.server = socket.create_server(("127.0.0.1", 0))
        self.port = f"tcp:127.0.0.1:{self.server.getsockname()[1]}"
        super().__init__(reply)

    def run(self):
        self.connection, _ = self.server.accept()
        super().run()

    def read(self, length):
        return self.connection.recv(length)

    def write(self, data):
        self.connection.sendall(data)

    def close(self):
        # macOS raises an error if the client has closed the connection
        with contextlib.suppress(OSError):
            self.connection.shutdown(socket.SHUT_RDWR)
        self.thread.join(10)
        self.connection.close()
        self.server.close()


class TestTcp(unittest.TestCase):
    device_class: type[FakeDevice] = TcpDevice

    def connect(self, reply):
        self.device = self.device_class(reply)
        self.com = ChameleonCom().open(self.device.port)
        self.addCleanup(self.device.close)
        self.addCleanup(self.com.close)

    def check_reply(self, chunks, data):
        """The client must get `data`, and stay in sync for the next command."""
        self.connect(lambda cmd, _: chunks if cmd == CMD else [frame(cmd, b"next")])

        response = self.com.send_cmd_sync(CMD)

        self.assertEqual((response.cmd, response.status), (CMD, SUCCESS))
        self.assertEqual(response.data, data)
        self.assertEqual(self.com.send_cmd_sync(OTHER_CMD).data, b"next")

    def test_many_commands_each_get_their_own_response(self):
        self.connect(lambda cmd, data: [frame(cmd, data)])

        for index in range(300):
            data = struct.pack("!H", index) * (index % 7)
            self.assertEqual(self.com.send_cmd_sync(CMD + index % 3, data).data, data)

    def test_largest_response(self):
        data = bytes(range(256)) * 16
        self.check_reply([frame(CMD, data)], data)

    def test_frame_split_across_reads(self):
        reply = frame(CMD, b"split")
        self.check_reply([reply[i : i + 1] for i in range(len(reply))], b"split")

    def test_joined_frames(self):
        self.check_reply([frame(CMD, b"first") + frame(OTHER_CMD, b"stray")], b"first")

    def test_garbage_before_frame(self):
        self.check_reply([b"\x00\xff\x42" + frame(CMD, b"data")], b"data")

    def test_resync_after_bad_lrc(self):
        good = frame(CMD, b"data")
        for name, position, length in [
            ("sof lrc", 1, 2),
            ("head lrc", 8, 9),
            ("data lrc", -1, len(good)),
        ]:
            with self.subTest(name):
                bad = bytearray(good)
                bad[position] ^= 0xFF
                self.check_reply([bytes(bad[:length]) + good], b"data")

    def test_resync_after_too_long_length(self):
        head = frame(CMD, bytes(ChameleonCom.data_max_length + 1))[:9]
        self.check_reply([head + frame(CMD, b"data")], b"data")

    def test_timeout(self):
        self.connect(lambda cmd, _: [] if cmd == CMD else [frame(cmd)])

        with self.assertRaises(TimeoutError):
            self.com.send_cmd_sync(CMD, timeout=0)
        self.assertEqual(self.com.send_cmd_sync(OTHER_CMD).status, SUCCESS)

    def test_late_response_is_not_used_for_the_next_command(self):
        replies = iter([[], [frame(CMD, b"late"), frame(OTHER_CMD)], [frame(CMD)]])
        self.connect(lambda cmd, _: next(replies))

        with self.assertRaises(TimeoutError):
            self.com.send_cmd_sync(CMD, timeout=0)
        # The late response arrives before the one for this command
        self.com.send_cmd_sync(OTHER_CMD)

        self.assertEqual(self.com.send_cmd_sync(CMD).data, b"")

    def test_callback_gets_the_response(self):
        self.connect(lambda cmd, _: [frame(cmd, b"data")])
        results = []
        done = threading.Event()

        def callback(*result):
            results.append(result)
            done.set()

        self.com.send_cmd_auto(CMD, callback=callback)

        self.assertTrue(done.wait(10))
        self.assertEqual(results, [(CMD, SUCCESS, b"data")])

    def test_callback_gets_one_timeout(self):
        self.connect(lambda cmd, _: [])
        results = []
        done = threading.Event()

        def callback(*result):
            results.append(result)
            done.set()

        self.com.send_cmd_auto(CMD, callback=callback, timeout=0)

        self.assertTrue(done.wait(10))
        time.sleep(0.3)  # several rounds of the timeout thread
        self.assertEqual(results, [(CMD, None, None)])

    def test_close_while_waiting(self):
        def close(cmd, _):
            self.com.close()
            return []

        self.connect(close)

        with self.assertRaises(NotOpenException):
            self.com.send_cmd_sync(CMD, timeout=60)

    def error_while_waiting(self):
        """The error that ends CMD. Fails if the command still waits long after its timeout."""
        errors = []

        def send():
            try:
                self.com.send_cmd_sync(CMD, timeout=0)
            except Exception as e:
                errors.append(e)

        thread = threading.Thread(target=send, daemon=True)
        thread.start()
        thread.join(5)
        self.assertFalse(thread.is_alive(), "the command still waits")
        self.assertEqual(len(errors), 1)
        return errors[0]

    def test_timeout_after_another_thread_sends_the_same_command(self):
        others = queue.SimpleQueue()
        replies = iter([[], [frame(CMD, b"other")]])

        def reply(cmd, _):
            chunks = next(replies)
            if not chunks:
                self.com.send_cmd_auto(CMD, callback=lambda *result: others.put(result))
            return chunks

        self.connect(reply)

        self.assertIsInstance(self.error_while_waiting(), TimeoutError)
        self.assertEqual(others.get(timeout=10), (CMD, SUCCESS, b"other"))

    def test_reconnect_while_waiting(self):
        def reconnect(cmd, _):
            self.com.close()
            self.com.open(self.device.port)
            return []

        self.connect(reconnect)

        # The command ends at once if it sees that the connection was closed
        self.assertIsInstance(
            self.error_while_waiting(), (NotOpenException, TimeoutError)
        )

    def test_close_after_sending(self):
        received = threading.Event()

        def reply(cmd, _):
            received.set()
            return []

        self.connect(reply)

        self.com.send_cmd_auto(CMD, close=True)

        self.assertTrue(received.wait(10))
        for _ in range(1000):
            if not self.com.isOpen():
                break
            time.sleep(0.01)
        self.assertFalse(self.com.isOpen())


@unittest.skipUnless(hasattr(os, "openpty"), "needs pseudo terminals")
class TestSerial(TestTcp):
    """The same tests over a serial port."""

    device_class = PtyDevice


if __name__ == "__main__":
    unittest.main()
