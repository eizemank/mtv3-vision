#!/usr/bin/env python3
"""External training server for the SeeSharp training UI.

Run on a computer with a GPU (or just a faster CPU) in the same network as
the device:

  pip install ultralytics
  python3 train_server.py --port 8090 --work ./train_jobs [--token SECRET]

Then choose "external server" in the device UI (http://<device>:8081/train)
and enter http://<this-computer>:8090. The device uploads a dataset version,
polls the progress and downloads the trained ONNX model.

For the MTV3 (RV1126) module the model must also be converted to RKNN; pass
the python interpreter of the RKNN Toolkit 1.x environment:

  python3 train_server.py --rknn-python ~/rknn-env/bin/python

API (plain HTTP, intended for a trusted local network):
  GET  /health                  server capabilities
  POST /jobs?epochs=&batch=&model=&rknn=   body: dataset tar -> {"id": ...}
  GET  /jobs/<id>               status.json + "log_tail"
  POST /jobs/<id>/cancel
  GET  /jobs/<id>/model.onnx | model.rknn
"""

import argparse
import json
import re
import shutil
import subprocess
import sys
import tarfile
import threading
import time
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

TRAINER = Path(__file__).resolve().parent / "train_dataset.py"
# Ultralytics weights (yolo11n.pt) or a classifier name (mobilenet_v3_small)
MODEL_NAME = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9_.-]{0,63}$")
JOB_ID = re.compile(r"^[a-f0-9]{12}$")
TERMINAL = ("done", "failed", "canceled")
MAX_UPLOAD = 8 * 1024 ** 3


class Jobs:
    """Runs uploaded jobs one at a time, in upload order."""

    def __init__(self, args):
        self.args = args
        self.work = Path(args.work).resolve()
        self.work.mkdir(parents=True, exist_ok=True)
        self.lock = threading.Lock()
        self.wake = threading.Condition(self.lock)
        self.queue = []
        self.processes = {}
        self.canceled = set()
        threading.Thread(target=self.worker, daemon=True).start()

    def directory(self, job_id):
        if not JOB_ID.match(job_id):
            return None
        path = self.work / job_id
        return path if path.is_dir() else None

    def submit(self, job_id, params):
        with self.wake:
            self.queue.append((job_id, params))
            self.wake.notify()

    def write_status(self, job_id, **status):
        path = self.work / job_id / "status.json"
        temporary = path.with_suffix(".json.tmp")
        temporary.write_text(json.dumps(status, ensure_ascii=False))
        temporary.replace(path)

    def worker(self):
        while True:
            with self.wake:
                while not self.queue:
                    self.wake.wait()
                job_id, params = self.queue.pop(0)
                if job_id in self.canceled:
                    continue
            self.run(job_id, params)

    def run(self, job_id, params):
        directory = self.work / job_id
        command = [sys.executable, str(TRAINER),
                   "--data", str(directory / "dataset"), "--out", str(directory),
                   "--epochs", str(params["epochs"]), "--batch", str(params["batch"]),
                   "--model", params["model"], "--workers", str(self.args.workers)]
        if self.args.device:
            command += ["--device", self.args.device]
        if params["rknn"]:
            command += ["--rknn-python", self.args.rknn_python]
            if self.args.rknn_script:
                command += ["--rknn-script", self.args.rknn_script]
            if self.args.rknn_float:
                command.append("--rknn-float")
        with open(directory / "train.log", "wb") as log:
            process = subprocess.Popen(command, cwd=self.work, stdout=log,
                                       stderr=subprocess.STDOUT)
            with self.lock:
                self.processes[job_id] = process
            code = process.wait()
        with self.lock:
            self.processes.pop(job_id, None)
            canceled = job_id in self.canceled
        status = self.status(job_id)
        if canceled:
            self.write_status(job_id, **{**status, "state": "canceled"})
        elif code != 0 and status.get("state") not in TERMINAL:
            self.write_status(job_id, **{
                **status, "state": "failed",
                "message": f"trainer exited with code {code}, see the log"})
        shutil.rmtree(directory / "dataset", ignore_errors=True)

    def status(self, job_id):
        try:
            return json.loads((self.work / job_id / "status.json").read_text())
        except (OSError, ValueError):
            return {"state": "queued", "epoch": 0, "history": []}

    def describe(self, job_id):
        status = self.status(job_id)
        with self.lock:
            alive = job_id in self.processes or any(
                queued == job_id for queued, _ in self.queue)
        if not alive and status.get("state") not in TERMINAL:
            # server was restarted while this job was running
            status.update(state="failed", message="training server was restarted")
        try:
            with open(self.work / job_id / "train.log", "rb") as log:
                log.seek(0, 2)
                log.seek(max(0, log.tell() - 6000))
                status["log_tail"] = log.read().decode("utf-8", "replace")
        except OSError:
            status["log_tail"] = ""
        return status

    def cancel(self, job_id):
        with self.lock:
            self.canceled.add(job_id)
            process = self.processes.get(job_id)
        if process:
            process.terminate()
        elif self.status(job_id).get("state") not in TERMINAL:
            self.write_status(job_id, state="canceled", epoch=0, history=[])


def extract_dataset(archive, target):
    """Unpack only plain files with safe relative names."""
    target.mkdir(parents=True)
    root = target.resolve()
    with tarfile.open(archive) as tar:
        for member in tar:
            destination = (root / member.name).resolve()
            if not member.isfile() or root not in destination.parents:
                continue
            destination.parent.mkdir(parents=True, exist_ok=True)
            with tar.extractfile(member) as source, open(destination, "wb") as output:
                shutil.copyfileobj(source, output)
    if not (target / "data.yaml").is_file() or not (target / "version.json").is_file():
        raise ValueError("archive is not a SeeSharp dataset version")


def capabilities(args):
    info = {"ok": True, "rknn": bool(args.rknn_python), "ultralytics": None,
            "device": args.device or "cpu"}
    try:
        import ultralytics
        info["ultralytics"] = ultralytics.__version__
        import torch
        if not args.device and torch.cuda.is_available():
            info["device"] = "cuda: " + torch.cuda.get_device_name(0)
    except Exception as error:  # reported to the UI by "Check server"
        info["warning"] = f"{type(error).__name__}: {error}"
    return info


def make_handler(jobs, args):
    class Handler(BaseHTTPRequestHandler):
        server_version = "SeeSharpTrain/1.0"

        def reply(self, code, payload):
            body = json.dumps(payload, ensure_ascii=False).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def authorized(self):
            if not args.token or self.headers.get("X-Train-Token", "") == args.token:
                return True
            self.reply(403, {"error": "wrong or missing training server token"})
            return False

        def job_path(self):
            """-> (job id, trailing part) for /jobs/<id>[/<part>]"""
            parts = [part for part in urlparse(self.path).path.split("/") if part]
            if len(parts) < 2 or parts[0] != "jobs" or not jobs.directory(parts[1]):
                return None, None
            return parts[1], parts[2] if len(parts) > 2 else ""

        def do_GET(self):
            if not self.authorized():
                return
            if urlparse(self.path).path == "/health":
                self.reply(200, capabilities(args))
                return
            job_id, part = self.job_path()
            if job_id is None:
                self.reply(404, {"error": "unknown job"})
            elif part == "":
                self.reply(200, jobs.describe(job_id))
            elif part in ("model.onnx", "model.rknn"):
                path = jobs.work / job_id / part
                if not path.is_file():
                    self.reply(404, {"error": f"{part} is not available"})
                    return
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(path.stat().st_size))
                self.end_headers()
                with open(path, "rb") as source:
                    shutil.copyfileobj(source, self.wfile)
            else:
                self.reply(404, {"error": "unknown resource"})

        def do_POST(self):
            if not self.authorized():
                return
            url = urlparse(self.path)
            if url.path == "/jobs":
                self.create_job(parse_qs(url.query))
                return
            job_id, part = self.job_path()
            if job_id is not None and part == "cancel":
                jobs.cancel(job_id)
                self.reply(200, {"status": "ok"})
            else:
                self.reply(404, {"error": "unknown job"})

        def create_job(self, query):
            def option(name, default):
                return query.get(name, [default])[0]

            try:
                params = {"epochs": max(1, min(int(option("epochs", "50")), 1000)),
                          "batch": max(1, min(int(option("batch", "16")), 128)),
                          "model": option("model", ""),
                          "rknn": option("rknn", "0") == "1"}
                length = int(self.headers.get("Content-Length", "0"))
            except ValueError:
                self.reply(400, {"error": "invalid job parameters"})
                return
            if params["model"] and not MODEL_NAME.match(params["model"]):
                self.reply(400, {"error": "invalid model name"})
                return
            if params["rknn"] and not args.rknn_python:
                self.reply(400, {"error": "this device needs an RKNN model: start "
                                          "train_server.py with --rknn-python"})
                return
            if not 0 < length <= MAX_UPLOAD:
                self.reply(400, {"error": "dataset archive is missing or too large"})
                return

            job_id = uuid.uuid4().hex[:12]
            directory = jobs.work / job_id
            directory.mkdir()
            archive = directory / "dataset.tar"
            try:
                with open(archive, "wb") as output:
                    remaining = length
                    while remaining:
                        chunk = self.rfile.read(min(remaining, 1 << 20))
                        if not chunk:
                            raise ValueError("upload interrupted")
                        output.write(chunk)
                        remaining -= len(chunk)
                extract_dataset(archive, directory / "dataset")
                archive.unlink()
            except (OSError, ValueError, tarfile.TarError) as error:
                shutil.rmtree(directory, ignore_errors=True)
                self.reply(400, {"error": f"bad dataset upload: {error}"})
                return
            jobs.write_status(job_id, state="queued", epoch=0,
                              epochs=params["epochs"], history=[])
            jobs.submit(job_id, params)
            print(f"{time.strftime('%H:%M:%S')} job {job_id} queued: {params}",
                  flush=True)
            self.reply(200, {"id": job_id})

        def log_message(self, pattern, *values):  # keep the console readable
            if "/jobs/" not in self.path or self.command != "GET":
                super().log_message(pattern, *values)

    return Handler


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8090)
    parser.add_argument("--work", default="train_jobs", help="job directory")
    parser.add_argument("--token", default="", help="require X-Train-Token")
    parser.add_argument("--device", default="", help="ultralytics device, e.g. 0")
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--rknn-python", default="",
                        help="python of the RKNN Toolkit environment (MTV3)")
    parser.add_argument("--rknn-script", default="", help="onnx2rknn_yolo.py path")
    parser.add_argument("--rknn-float", action="store_true",
                        help="convert RKNN models without uint8 quantization")
    args = parser.parse_args()

    jobs = Jobs(args)
    server = ThreadingHTTPServer((args.host, args.port), make_handler(jobs, args))
    print(f"SeeSharp training server: http://{args.host}:{args.port}/ "
          f"(jobs in {jobs.work})", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
