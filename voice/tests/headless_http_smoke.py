"""Check the headless service and request validation without model weights."""

import http.client
import io
import json
import os
import secrets
import socket
import subprocess
import sys
import time
import wave
from contextlib import contextmanager


def request(port, method, path, *, body=None, headers=None, timeout=5):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        connection.request(method, path, body, headers or {})
        response = connection.getresponse()
        return response.status, response.read()
    finally:
        connection.close()


def silence_wav(seconds):
    output = io.BytesIO()
    with wave.open(output, "wb") as wav:
        wav.setnchannels(1)
        wav.setsampwidth(2)
        wav.setframerate(16000)
        wav.writeframes(bytes(16000 * 2 * seconds))
    return output.getvalue()


@contextmanager
def serve_voice(executable, *args, quiet=False):
    with socket.socket() as endpoint:
        endpoint.bind(("127.0.0.1", 0))
        port = endpoint.getsockname()[1]
    token = secrets.token_urlsafe(18)
    environment = dict(os.environ, HMI_HTTP_TOKEN=token, HMI_HTTP_ORIGIN="")
    command = [executable, "--http", "--port", str(port), *args]
    authorized = {"Authorization": f"Bearer {token}"}
    output = subprocess.DEVNULL if quiet else None

    with subprocess.Popen(command, env=environment, stdout=output, stderr=output) as server:
        try:
            deadline = time.monotonic() + 10
            while True:
                if server.poll() is not None:
                    raise RuntimeError(f"Voice exited during startup with code {server.returncode}")
                try:
                    status, body = request(port, "GET", "/health", headers=authorized, timeout=1)
                    break
                except OSError:
                    if time.monotonic() >= deadline:
                        raise
                    time.sleep(0.05)
            if status != 200 or json.loads(body).get("ready") is not True:
                raise RuntimeError(f"Voice was not ready (health status {status})")
            yield port, authorized
        finally:
            server.terminate()
            try:
                server.wait(5)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
                raise
        if server.returncode != 0:
            raise RuntimeError(f"Voice shutdown failed with code {server.returncode}")


def main():
    with serve_voice(sys.argv[1], "--max-audio-seconds", "1", "--inference-slots", "2",
                     "--inference-queue", "0") as (port, authorized):
        assert request(port, "GET", "/health")[0] == 401
        status, body = request(port, "GET", "/health", headers=authorized)
        health = json.loads(body)
        assert status == 200 and health["inference_slots"] == 2 and health["inference_queue_capacity"] == 0
        assert health["inference_queued"] == health["inference_active"] == 0
        assert request(port, "POST", "/v1/asr", body=b"bad", headers=authorized)[0] == 415
        wav_headers = {**authorized, "Content-Type": "audio/wav"}
        assert request(port, "POST", "/v1/asr", body=b"bad", headers=wav_headers)[0] == 400
        # A 60-second WAV must reach session validation, without loading a model here.
        status, body = request(port, "POST", "/v1/asr", body=silence_wav(60), headers=wav_headers)
        assert status == 400 and "up to 1 seconds" in json.loads(body)["error"], (status, body)
        assert request(port, "POST", "/v1/asr", body=silence_wav(63), headers=wav_headers)[0] == 413


if __name__ == "__main__":
    main()
