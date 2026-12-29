#!/usr/bin/env python3
"""Local small-model speech recognition for the Linux host agent.

Speech input is a platform capability, not an agent-core one: iOS uses
SFSpeechRecognizer, Android uses SpeechRecognizer, and the Linux desktop runs
a small local streaming model (sherpa-onnx zipformer, ~30 MB) through this
helper. No network call and no audio leaves the machine; the transcript goes
back to the host agent as ordinary user text ("[语音] ...").

Model files live in ~/.wanyi-host/models/asr (or WANYI_ASR_DIR, or
sim/models/asr in a source checkout) and are fetched by
sim/tools/fetch_models.sh --asr:
  transducer: encoder*.onnx, decoder*.onnx, joiner*.onnx, tokens.txt
  streaming zipformer2 CTC: model.int8.onnx (or model.onnx), tokens.txt

Usage:
  asr.py transcribe <audio> [--models DIR]
  asr.py listen [--seconds N] [--models DIR]
  asr.py check [--models DIR]

Output is one line per event (tab separated, flushed):
  meta\t<kind>\t<dir>  model kind (transducer | zipformer2_ctc) and directory
  partial\t<text>      interim transcript changed (listen)
  final\t<text>        transcript (possibly empty when no speech was heard)
  error\t<message>     what is missing or failed

Runtime dependencies: python3, numpy, sherpa-onnx (pip install sherpa-onnx);
ffmpeg for non-16 kHz input (16 kHz mono 16-bit WAV works without it);
arecord or pw-record for microphone capture.
"""
import argparse
import os
import select
import shutil
import subprocess
import sys
import time

SAMPLE_RATE = 16000
# Endpoint rule: an utterance ends after a second of trailing silence once
# something was decoded, so listen() can stop without a key release.
ENDPOINT_RULE1 = 2.4
ENDPOINT_RULE2 = 1.0
ENDPOINT_RULE3 = 20.0


def emit(kind, text):
    clean = str(text).replace("\t", " ").replace("\n", " ").strip()
    sys.stdout.write(kind + "\t" + clean + "\n")
    sys.stdout.flush()


def emit_meta(files, directory):
    sys.stdout.write("meta\t" + files["kind"] + "\t" + directory + "\n")
    sys.stdout.flush()


def _pick_onnx(directory, prefix):
    try:
        names = sorted(os.listdir(directory))
    except OSError:
        return None
    matches = [n for n in names if n.startswith(prefix) and n.endswith(".onnx")]
    if not matches:
        return None
    # Prefer an int8-quantized file when the directory has several variants.
    matches.sort(key=lambda n: (0 if ".int8." in n else 1, n))
    return os.path.join(directory, matches[0])


def model_files(directory):
    """Returns the file map for a model directory, or None when incomplete."""
    tokens = os.path.join(directory, "tokens.txt")
    if not os.path.isfile(tokens):
        return None
    encoder = _pick_onnx(directory, "encoder")
    decoder = _pick_onnx(directory, "decoder")
    joiner = _pick_onnx(directory, "joiner")
    if encoder and decoder and joiner:
        return {
            "kind": "transducer",
            "tokens": tokens,
            "encoder": encoder,
            "decoder": decoder,
            "joiner": joiner,
        }
    for name in ("model.int8.onnx", "model.onnx"):
        model = os.path.join(directory, name)
        if os.path.isfile(model):
            return {"kind": "zipformer2_ctc", "tokens": tokens, "model": model}
    return None


def find_model_dir(explicit):
    candidates = []
    if explicit:
        candidates.append(explicit)
    env = os.environ.get("WANYI_ASR_DIR")
    if env:
        candidates.append(env)
    candidates.append(os.path.join(os.path.expanduser("~"), ".wanyi-host", "models", "asr"))
    src = os.environ.get("WANYI_SOURCE_DIR")
    if src:
        candidates.append(os.path.join(src, "sim", "models", "asr"))
    here = os.path.dirname(os.path.abspath(__file__))
    candidates.append(os.path.normpath(os.path.join(here, "..", "..", "sim", "models", "asr")))
    for directory in candidates:
        if model_files(directory):
            return directory
    return None


def make_recognizer(files):
    import sherpa_onnx

    common = dict(
        num_threads=2,
        sample_rate=SAMPLE_RATE,
        feature_dim=80,
        enable_endpoint_detection=True,
        rule1_min_trailing_silence=ENDPOINT_RULE1,
        rule2_min_trailing_silence=ENDPOINT_RULE2,
        rule3_min_utterance_length=ENDPOINT_RULE3,
        decoding_method="greedy_search",
    )
    if files["kind"] == "transducer":
        return sherpa_onnx.OnlineRecognizer.from_transducer(
            tokens=files["tokens"],
            encoder=files["encoder"],
            decoder=files["decoder"],
            joiner=files["joiner"],
            **common,
        )
    return sherpa_onnx.OnlineRecognizer.from_zipformer2_ctc(
        tokens=files["tokens"], model=files["model"], **common
    )


def pcm_to_samples(data):
    if len(data) % 2:
        data = data[: len(data) - 1]
    import numpy as np

    return np.frombuffer(data, dtype=np.int16).astype(np.float32) / 32768.0


def read_audio(path):
    """Decodes an audio file to float32 mono 16 kHz samples."""
    if not os.path.isfile(path):
        raise RuntimeError(f"audio file not found: {path}")
    if shutil.which("ffmpeg"):
        proc = subprocess.run(
            [
                "ffmpeg", "-hide_banner", "-loglevel", "error", "-i", path,
                "-f", "s16le", "-ac", "1", "-ar", str(SAMPLE_RATE), "-",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        if proc.returncode != 0 or not proc.stdout:
            detail = proc.stderr.decode("utf-8", "replace").strip()[-200:]
            raise RuntimeError(f"cannot decode audio {path}: {detail or 'ffmpeg produced no audio'}")
        return pcm_to_samples(proc.stdout)
    import wave

    try:
        with wave.open(path, "rb") as handle:
            if (handle.getframerate() != SAMPLE_RATE or handle.getnchannels() != 1 or
                    handle.getsampwidth() != 2):
                raise RuntimeError(
                    "audio must be 16 kHz mono 16-bit WAV (install ffmpeg to convert other formats)")
            return pcm_to_samples(handle.readframes(handle.getnframes()))
    except wave.Error as exc:
        raise RuntimeError(f"cannot read WAV {path}: {exc}") from exc


def _needs_space(left, right):
    return left.isascii() and left.isalnum() and right.isascii() and right.isalnum()


def join_units(units):
    out = ""
    for unit in units:
        if out and _needs_space(out[-1], unit[0]):
            out += " "
        out += unit
    return out


class Stream:
    """Feeds PCM chunks to one online stream, accumulating finished utterances."""

    def __init__(self, recognizer):
        self.rec = recognizer
        self.stream = recognizer.create_stream()
        self.units = []

    def current(self):
        try:
            return self.rec.get_result(self.stream).strip()
        except Exception:  # noqa: BLE001
            return ""

    def feed(self, samples):
        """Returns True when an endpoint ended an utterance with text."""
        if len(samples) == 0:
            return False
        self.stream.accept_waveform(SAMPLE_RATE, samples)
        while self.rec.is_ready(self.stream):
            self.rec.decode_stream(self.stream)
        if self.rec.is_endpoint(self.stream):
            text = self.current()
            if text:
                self.units.append(text)
            self.rec.reset(self.stream)
            return bool(text)
        return False

    def finish(self):
        self.stream.input_finished()
        while self.rec.is_ready(self.stream):
            self.rec.decode_stream(self.stream)
        text = self.current()
        if text:
            self.units.append(text)
        return join_units(self.units)


def locate(explicit):
    directory = find_model_dir(explicit)
    if not directory:
        where = explicit or os.environ.get("WANYI_ASR_DIR") or "~/.wanyi-host/models/asr"
        raise RuntimeError(
            f"ASR model not found in {where} (expected encoder*/decoder*/joiner*.onnx + "
            "tokens.txt, or model.int8.onnx + tokens.txt); "
            "run sim/tools/fetch_models.sh --asr or set WANYI_ASR_DIR")
    return directory, model_files(directory)


def cmd_check(args):
    directory, files = locate(args.models)
    make_recognizer(files)
    emit("final", f"ok {files['kind']} {directory}")


def cmd_transcribe(args):
    directory, files = locate(args.models)
    emit_meta(files, directory)
    recognizer = make_recognizer(files)
    samples = read_audio(args.audio)
    stream = Stream(recognizer)
    chunk = 1600  # 100 ms
    for start in range(0, len(samples), chunk):
        stream.feed(samples[start:start + chunk])
    emit("final", stream.finish())


def start_recorder():
    if shutil.which("arecord"):
        return subprocess.Popen(
            ["arecord", "-q", "-t", "raw", "-f", "S16_LE", "-r", str(SAMPLE_RATE), "-c", "1"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if shutil.which("pw-record"):
        return subprocess.Popen(
            ["pw-record", "--format", "s16", "--rate", str(SAMPLE_RATE), "--channels", "1", "-"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    raise RuntimeError("no microphone capture tool: install alsa-utils (arecord) or pipewire (pw-record)")


def cmd_listen(args):
    directory, files = locate(args.models)
    emit_meta(files, directory)
    recognizer = make_recognizer(files)
    seconds = max(1.0, min(float(args.seconds), 60.0))
    proc = start_recorder()
    stream = Stream(recognizer)
    last_partial = ""
    deadline = time.monotonic() + seconds
    fd = proc.stdout.fileno()
    # On an interactive terminal Enter (or Ctrl-D) stops listening early
    # without waiting for the timeout; a piped stdin belongs to the caller
    # and is never read here.
    stdin_fd = sys.stdin.fileno() if sys.stdin.isatty() else None
    ended_by_eof = False
    try:
        while not stream.units:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            watched = [fd] + ([stdin_fd] if stdin_fd is not None else [])
            ready, _, _ = select.select(watched, [], [], min(remaining, 0.2))
            if stdin_fd is not None and stdin_fd in ready:
                try:
                    os.read(stdin_fd, 64)
                except OSError:
                    pass
                break
            if fd not in ready:
                continue
            data = os.read(fd, 6400)  # 200 ms
            if not data:
                ended_by_eof = True
                break
            stream.feed(pcm_to_samples(data))
            partial = stream.current()
            if partial and partial != last_partial:
                last_partial = partial
                emit("partial", partial)
    except KeyboardInterrupt:
        pass
    finally:
        already_exited = proc.poll() is not None
        returncode = proc.returncode if already_exited else None
        if not already_exited:
            try:
                proc.terminate()
                proc.wait(timeout=1)
            except Exception:  # noqa: BLE001
                try:
                    proc.kill()
                except Exception:  # noqa: BLE001
                    pass
        try:
            if proc.stdout is not None:
                proc.stdout.close()
        except Exception:  # noqa: BLE001
            pass
    detail = ""
    if proc.stderr is not None:
        detail = proc.stderr.read().decode("utf-8", "replace").strip()
        proc.stderr.close()
    if ended_by_eof and already_exited and returncode not in (0, None) and detail:
        emit("error", "microphone capture failed: " + detail.splitlines()[-1])
        return 1
    emit("final", stream.finish())


def main():
    parser = argparse.ArgumentParser(description="Local small-model ASR for the host agent")
    sub = parser.add_subparsers(dest="mode")
    transcribe = sub.add_parser("transcribe")
    transcribe.add_argument("audio")
    transcribe.add_argument("--models", default="")
    listen = sub.add_parser("listen")
    listen.add_argument("--seconds", type=float, default=15.0)
    listen.add_argument("--models", default="")
    check = sub.add_parser("check")
    check.add_argument("--models", default="")
    args = parser.parse_args()
    try:
        if args.mode == "transcribe":
            return cmd_transcribe(args)
        elif args.mode == "listen":
            return cmd_listen(args)
        elif args.mode == "check":
            return cmd_check(args)
        else:
            parser.print_help()
            return 2
    except Exception as exc:  # noqa: BLE001
        emit("error", str(exc))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
