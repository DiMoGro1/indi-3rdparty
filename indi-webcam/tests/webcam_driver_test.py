#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 The INDI Webcam contributors
"""Run one test of indi_webcam_ccd against a fake IP camera.

The fake camera is a TCP server on 127.0.0.1 that sends a live YUV4MPEG2 stream at a
fixed frame rate. FFmpeg opens tcp://127.0.0.1:<port> like the stream of an IP camera
(capture device "IP Camera"). The camera can be switched off (it stops sending, closes
its port and refuses new connections) and on again, so the tests need no network and
no camera.

Usage: webcam_driver_test.py <path/to/indi_webcam_ccd> <test>"""
import os
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

DEVICE = "INDI Webcam"


class FakeCamera:
    """A live YUV4MPEG2 stream over TCP, one stream per connection."""

    def __init__(self, width=64, height=48, fps=10, user_agent=None):
        """With @user_agent the camera is an HTTP server that sends the stream only to
        clients with this User-Agent and answers others with 403 Forbidden."""
        self.width, self.height, self.fps, self.user_agent = width, height, fps, user_agent
        probe = socket.socket()
        probe.bind(("127.0.0.1", 0))
        self.port = probe.getsockname()[1]
        probe.close()
        self.url = f"http://127.0.0.1:{self.port}/stream" if user_agent else f"tcp://127.0.0.1:{self.port}"
        self.server = None
        self.clients = []
        self.lock = threading.Lock()
        self.on()

    def on(self):
        self.running = True
        self.server = socket.socket()
        self.server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.server.bind(("127.0.0.1", self.port))
        self.server.listen()
        threading.Thread(target=self._accept, args=(self.server,), daemon=True).start()

    def off(self):
        """Stops sending and refuses new connections. Open connections stay open but
        silent, as when a camera loses power or the network goes down."""
        self.running = False
        self.server.close()

    def close(self):
        self.off()
        with self.lock:
            for client in self.clients:
                client.close()

    def _accept(self, server):
        while True:
            try:
                client, _ = server.accept()
            except OSError:
                return
            with self.lock:
                self.clients.append(client)
            threading.Thread(target=self._send, args=(client,), daemon=True).start()

    def _send(self, client):
        header = f"YUV4MPEG2 W{self.width} H{self.height} F{self.fps}:1 Ip A1:1 C420jpeg\n".encode()
        chroma = bytes([128]) * (self.width * self.height // 2)
        try:
            if self.user_agent:
                request = b""
                while b"\r\n\r\n" not in request:
                    data = client.recv(4096)
                    if not data:
                        return
                    request += data
                if f"\r\nUser-Agent: {self.user_agent}\r\n".encode() not in request:
                    client.sendall(b"HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                    client.close()
                    return
                client.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nConnection: close\r\n\r\n")
            client.sendall(header)
            n = 0
            while self.running:
                luma = bytes([16 + (n * 10) % 200]) * (self.width * self.height)
                client.sendall(b"FRAME\n" + luma + chroma)
                n += 1
                time.sleep(1 / self.fps)
        except OSError:
            pass


class Rig:
    """indiserver on a free port running the driver, with its own HOME for the configuration."""

    def __init__(self, driver, home=None):
        self.driver = driver
        self.home = home or tempfile.TemporaryDirectory()
        os.makedirs(os.path.join(self.home.name, ".indi"), exist_ok=True)
        self.env = dict(os.environ, HOME=self.home.name)
        probe = socket.socket()
        probe.bind(("127.0.0.1", 0))
        self.port = probe.getsockname()[1]
        probe.close()
        self.output = open(os.path.join(self.home.name, "server.log"), "a")
        self.server = subprocess.Popen(["indiserver", "-u", f"/tmp/indi-webcam-test-{self.port}", "-p",
                                        str(self.port), "-r", "0", driver],
                                       env=self.env, stdout=self.output, stderr=self.output, start_new_session=True)
        wait_for(lambda: self.get("CONNECTION.CONNECT") is not None, 15, "the driver to start")

    def set(self, expression):
        subprocess.run(["indi_setprop", "-p", str(self.port), f"{DEVICE}.{expression}"], env=self.env,
                       capture_output=True, timeout=10)

    def get(self, name):
        result = subprocess.run(["indi_getprop", "-p", str(self.port), "-t", "2", f"{DEVICE}.{name}"],
                                env=self.env, capture_output=True, text=True, timeout=10)
        for line in result.stdout.splitlines():
            key, _, value = line.partition("=")
            if key == f"{DEVICE}.{name}":
                return value
        return None

    def connect(self, url, fails=False):
        self.set("CAPTURE_DEVICE.IP Camera=On")
        self.set(f"ONLINE_PATH.URL_PATH={url}")
        self.set("CONNECTION.CONNECT=On")
        if fails:
            time.sleep(5)
            check(self.get("CONNECTION.CONNECT") == "Off", "connecting fails")
            return
        wait_for(lambda: self.get("CONNECTION.CONNECT") == "On", 20, "the connection")

    def disconnect(self):
        self.set("CONNECTION.DISCONNECT=On")
        wait_for(lambda: self.get("CONNECTION.CONNECT") == "Off", 10, "the disconnection")

    def start_exposure(self, seconds):
        self.set(f"CCD_EXPOSURE.CCD_EXPOSURE_VALUE={seconds}")
        time.sleep(0.5)

    def expose(self, seconds, timeout=30):
        """Takes an exposure and returns the final state of CCD_EXPOSURE (Ok or Alert).
        Fails when the driver stops answering clients for more than 15 s."""
        self.start_exposure(seconds)
        deadline = time.monotonic() + timeout
        answered = time.monotonic()
        while time.monotonic() < deadline:
            state = self.get("CCD_EXPOSURE._STATE")
            if state is not None:
                answered = time.monotonic()
                if state in ("Ok", "Alert"):
                    return state
            elif self.server.poll() is not None:
                raise AssertionError("indiserver ended")
            elif time.monotonic() - answered > 15:
                raise AssertionError("the driver does not answer clients any more")
            time.sleep(0.2)
        raise AssertionError(f"the exposure did not end within {timeout} s")

    def alive(self):
        return self.server.poll() is None and self.get("CONNECTION.CONNECT") is not None

    def stop(self):
        try:
            os.killpg(self.server.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        self.server.wait()
        self.output.close()

    def close(self):
        self.stop()
        self.home.cleanup()


def check(condition, message):
    if not condition:
        raise AssertionError(message)
    print(f"ok: {message}", flush=True)


def wait_for(condition, timeout, what):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if condition():
            return
        time.sleep(0.2)
    raise AssertionError(f"timed out waiting for {what}")


def test_camera_lost(driver):
    """The camera goes away during a session and comes back (camera switched off,
    network down). The exposure must fail with a message instead of reconnecting
    forever, and a later exposure must work again without reconnecting."""
    camera = FakeCamera()
    rig = Rig(driver)
    try:
        rig.connect(camera.url)
        check(rig.expose(0.1) == "Ok", "an exposure works while the camera sends")
        camera.off()
        check(rig.expose(0.1, timeout=60) == "Alert", "the exposure fails when the camera is gone")
        check(rig.alive(), "the driver still answers")
        check(rig.expose(0.1) == "Alert", "the next exposure fails too while the camera is gone")
        camera.on()
        check(rig.expose(0.1) == "Ok", "an exposure works again once the camera is back, without reconnecting")
        check(rig.get("CONNECTION.CONNECT") == "On", "the driver stayed connected")
    finally:
        rig.close()
        camera.close()


def test_disconnect_during_exposure(driver):
    """A client disconnects during an 8 bit exposure, connects again and takes a 16 bit
    one: the output buffer of the interrupted exposure is half the size the 16 bit
    frame needs."""
    camera = FakeCamera(640, 480)
    rig = Rig(driver)
    try:
        rig.connect(camera.url)
        rig.set("OUTPUT_FORMAT_OPTION.8 bit RGB=On")
        rig.start_exposure(5)
        rig.disconnect()
        rig.connect(camera.url)
        rig.set("OUTPUT_FORMAT_OPTION.16 bit RGB=On")
        check(rig.expose(0.1) == "Ok", "a 16 bit exposure after an interrupted 8 bit one works")
        check(rig.alive(), "the driver still answers")
    finally:
        rig.close()
        camera.close()


def test_ffmpeg_options(driver):
    """FFMPEG_OPTIONS reach avformat_open_input() and are saved with the configuration.
    The camera is an HTTP server that sends its stream only to the User-Agent
    "indi-webcam-test", which FFmpeg sends only with the option user_agent."""
    options = "user_agent=indi-webcam-test,no_such_option=1"
    camera = FakeCamera(user_agent="indi-webcam-test")
    rig = Rig(driver)
    try:
        rig.connect(camera.url, fails=True)
        rig.set(f"FFMPEG_OPTIONS.OPTIONS={options}")
        rig.connect(camera.url)
        check(True, "connecting works with the option user_agent and an unknown option")
        check(rig.expose(0.1) == "Ok", "an exposure works")
        rig.set("CONFIG_PROCESS.CONFIG_SAVE=On")
        time.sleep(1)
        rig.stop()
        rig = Rig(driver, home=rig.home)
        check(rig.get("FFMPEG_OPTIONS.OPTIONS") == options, "the options are restored from the configuration")
    finally:
        rig.close()
        camera.close()


TESTS = {
    "camera_lost": test_camera_lost,
    "disconnect_during_exposure": test_disconnect_during_exposure,
    "ffmpeg_options": test_ffmpeg_options,
}


def main():
    if len(sys.argv) != 3 or sys.argv[2] not in TESTS:
        sys.exit(f"usage: {sys.argv[0]} <indi_webcam_ccd> <{'|'.join(TESTS)}>")
    TESTS[sys.argv[2]](sys.argv[1])
    print("passed")


if __name__ == "__main__":
    main()
