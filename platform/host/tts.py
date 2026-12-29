#!/usr/bin/env python3
"""Local small-model text-to-speech for the Linux host agent.

Speech output is a platform capability, not an agent-core one: iOS uses
AVSpeechSynthesizer, Android uses TextToSpeech, and the Linux desktop runs a
small local model (sherpa-onnx VITS, ~121 MB) through this helper. No network
call and no text leaves the machine.

Model files live in ~/.wanyi-host/models/tts (or WANYI_TTS_DIR, or
sim/models/tts in a source checkout) and are fetched by
sim/tools/fetch_models.sh --tts:
  vits: <name>.onnx, lexicon.txt, tokens.txt, optional *.fst (text rules)
  matcha: model*.onnx + vocoder*.onnx, lexicon.txt, tokens.txt

Usage:
  tts.py speak [text] [--models DIR] [--sid N] [--speed F] [--player CMD]
               [--out FILE] [--no-play]
  tts.py check [--models DIR]

Text comes from the positional argument or, when omitted, from stdin. Output
is one line per event (tab separated, flushed):
  meta\t<kind>\t<dir>   model kind (vits | matcha) and directory
  ready\tchunks=N\tplayer=<cmd>   first audio chunk rendered, playback started
  final\t<text>         result ("spoken", "quiet", a WAV path, or "silent")
  error\t<message>      what is missing or failed

`speak` strips markdown markup and code fences from the text, splits the rest
into sentences, synthesizes them one by one and streams 16-bit mono PCM into
the system player as it is generated, so audio starts after the first sentence
instead of waiting for the whole reply. With --out it writes the PCM into a
WAV file (no player unless --play is given).

Playback stops when the player exits (another speak, or the user stopped it)
or when the parent process that spawned this helper exits (killing a previous
speak is how the host agent interrupts speech).

Runtime dependencies: python3, numpy, sherpa-onnx (pip install sherpa-onnx);
one of pw-play, paplay, aplay, ffplay for playback.
"""
import argparse
import os
import re
import shutil
import signal
import subprocess
import sys
import wave

# Characters that carry no spoken content: a reply made only of code,
# markdown symbols, numbers or whitespace stays silent instead of reading
# symbols aloud.
_SILENT = set('`~!@#$%^&*()_+-=[]{}|\\:;"\'<>,.?/ \t\r\n0123456789'
              '，。！？、；：‘’“”（）【】《》—…·　')

_CODE_FENCE = re.compile(r"```.*?```", re.S)
_INLINE_CODE = re.compile(r"`([^`]*)`")
_MD_LINK = re.compile(r"\[([^\]]*)\]\([^)]*\)")
_MD_HEAD = re.compile(r"(?m)^\s{0,3}#{1,6}\s*")
_MD_EMPH = re.compile(r"(\*\*|__|\*|_)")


def emit(kind, text):
    clean = str(text).replace("\t", " ").replace("\n", " ").strip()
    try:
        sys.stdout.write(kind + "\t" + clean + "\n")
        sys.stdout.flush()
    except (BrokenPipeError, OSError):
        # The host closed its read end once playback started: later events
        # (final) are best-effort.
        pass


def emit_meta(kind, directory):
    try:
        sys.stdout.write("meta\t" + kind + "\t" + directory + "\n")
        sys.stdout.flush()
    except (BrokenPipeError, OSError):
        pass


def speakable_text(text):
    """Turns reply text (possibly markdown) into plain text worth reading.

    Code blocks are dropped (reading code aloud is noise); when a reply is
    only code, a short notice is returned instead of silence. Markdown
    headings/emphasis/links/backticks are reduced to their text.
    """
    had_code = bool(_CODE_FENCE.search(text))
    cleaned = _CODE_FENCE.sub("", text)
    cleaned = _INLINE_CODE.sub(r"\1", cleaned)
    cleaned = _MD_LINK.sub(r"\1", cleaned)
    cleaned = _MD_HEAD.sub("", cleaned)
    cleaned = _MD_EMPH.sub("", cleaned)
    if not has_speech(cleaned):
        return "回复包含代码，请查看屏幕。" if had_code else ""
    return cleaned


def has_speech(text):
    return any(ch not in _SILENT for ch in text)


def _find_onnx(directory):
    """Returns (model, vocoder) paths for a TTS model directory, or (None, None).

    A Matcha model has a separate vocoder*.onnx; a VITS model is a single
    *.onnx and never has one.
    """
    try:
        names = sorted(n for n in os.listdir(directory) if n.endswith(".onnx"))
    except OSError:
        return None, None
    vocoders = [n for n in names if "vocoder" in n or "vocos" in n]
    models = [n for n in names if n not in vocoders]
    if not models:
        return None, None
    model = models[0]
    for hint in ("model-steps", "model", "vits", "kokoro", "matcha"):
        match = next((n for n in models if n.startswith(hint)), None)
        if match:
            model = match
            break
    return (os.path.join(directory, model),
            os.path.join(directory, vocoders[0]) if vocoders else None)


def model_files(directory):
    """Returns the file map for a TTS model directory, or None when incomplete."""
    tokens = os.path.join(directory, "tokens.txt")
    lexicon = os.path.join(directory, "lexicon.txt")
    if not os.path.isfile(tokens) or not os.path.isfile(lexicon):
        return None
    model, vocoder = _find_onnx(directory)
    if not model:
        return None
    fsts = []
    try:
        fsts = [os.path.join(directory, n) for n in sorted(os.listdir(directory))
                if n.endswith(".fst")]
    except OSError:
        pass
    return {
        "kind": "matcha" if vocoder else "vits",
        "model": model,
        "vocoder": vocoder,
        "lexicon": lexicon,
        "tokens": tokens,
        "fsts": ",".join(fsts),
    }


def find_model_dir(explicit):
    candidates = []
    if explicit:
        candidates.append(explicit)
    env = os.environ.get("WANYI_TTS_DIR")
    if env:
        candidates.append(env)
    candidates.append(os.path.join(os.path.expanduser("~"), ".wanyi-host", "models", "tts"))
    src = os.environ.get("WANYI_SOURCE_DIR")
    if src:
        candidates.append(os.path.join(src, "sim", "models", "tts"))
    here = os.path.dirname(os.path.abspath(__file__))
    candidates.append(os.path.normpath(os.path.join(here, "..", "..", "sim", "models", "tts")))
    for directory in candidates:
        if model_files(directory):
            return directory
    return None


def make_tts(files):
    import sherpa_onnx

    common = dict(num_threads=2, provider="cpu", debug=False)
    if files["vocoder"]:
        model = sherpa_onnx.OfflineTtsModelConfig(
            matcha=sherpa_onnx.OfflineTtsMatchaModelConfig(
                acoustic_model=files["model"],
                vocoder=files["vocoder"],
                lexicon=files["lexicon"],
                tokens=files["tokens"],
                noise_scale=0.667,
                length_scale=1.0,
            ),
            **common,
        )
    else:
        model = sherpa_onnx.OfflineTtsModelConfig(
            vits=sherpa_onnx.OfflineTtsVitsModelConfig(
                model=files["model"],
                lexicon=files["lexicon"],
                tokens=files["tokens"],
                noise_scale=0.667,
                noise_scale_w=0.8,
                length_scale=1.0,
            ),
            **common,
        )
    return sherpa_onnx.OfflineTts(sherpa_onnx.OfflineTtsConfig(
        model=model, rule_fsts=files["fsts"], max_num_sentences=1, silence_scale=0.2))


def locate(explicit):
    directory = find_model_dir(explicit)
    if not directory:
        where = explicit or os.environ.get("WANYI_TTS_DIR") or "~/.wanyi-host/models/tts"
        raise RuntimeError(
            f"TTS model not found in {where} (expected <name>.onnx + lexicon.txt + "
            "tokens.txt); run sim/tools/fetch_models.sh --tts or set WANYI_TTS_DIR")
    return directory, model_files(directory)


def split_sentences(text):
    """Splits text into speakable chunks at sentence punctuation and newlines.

    A long sentence is also cut at a comma once the pending chunk is long
    enough to speak, so the first audio starts sooner instead of waiting for
    a whole long sentence to synthesize.
    """
    chunks = []
    current = ""
    for ch in text:
        if ch in "\r\n":
            if current.strip():
                chunks.append(current.strip())
            current = ""
            continue
        current += ch
        if ch in "。！？!?；;":
            if current.strip():
                chunks.append(current.strip())
            current = ""
        elif ch in "，,、" and len(current.strip()) >= 12:
            if current.strip():
                chunks.append(current.strip())
            current = ""
    if current.strip():
        chunks.append(current.strip())
    return chunks


def to_pcm16(samples):
    import numpy as np
    return np.clip(np.array(samples) * 32767.0, -32768, 32767).astype(np.int16).tobytes()


def player_argv(player, rate):
    """Returns the player argv for raw 16-bit mono PCM at `rate` on stdin."""
    name = player
    if not name:
        for candidate in ("pw-play", "paplay", "aplay", "ffplay"):
            if shutil.which(candidate):
                name = candidate
                break
    if not name:
        raise RuntimeError("no audio player found: install pipewire (pw-play), pulseaudio "
                           "(paplay), alsa-utils (aplay) or ffmpeg (ffplay)")
    if name == "pw-play":
        return ["pw-play", "--format=s16", f"--rate={rate}", "--channels=1", "-"]
    if name == "paplay":
        return ["paplay", "--raw", "--format=s16le", "--rate", str(rate),
                "--channels=1", "--client-name=wanyi-host"]
    if name == "aplay":
        return ["aplay", "-q", "-t", "raw", "-f", "S16_LE", "-r", str(rate), "-c", "1", "-"]
    if name == "ffplay":
        return ["ffplay", "-nodisp", "-autoexit", "-loglevel", "error",
                "-f", "s16le", "-ar", str(rate), "-ac", "1", "-i", "pipe:0"]
    if shutil.which(name):
        return [name]
    raise RuntimeError(f"audio player not found: {name}")


def _parent_gone(original_parent):
    """True when the process that spawned this helper has exited."""
    if os.getppid() != original_parent:
        return True
    try:
        os.kill(original_parent, 0)
    except OSError:
        return True
    return False


def cmd_check(args):
    directory, files = locate(args.models)
    tts = make_tts(files)
    emit_meta(files["kind"], directory)
    emit("final", f"ok {files['kind']} {directory} sr={tts.sample_rate}")


def cmd_speak(args):
    directory, files = locate(args.models)
    emit_meta(files["kind"], directory)
    raw = args.text if args.text is not None else sys.stdin.read()
    # WANYI_TTS_OUT renders to a WAV file instead of playing (used by tests).
    out_path = args.out or os.environ.get("WANYI_TTS_OUT", "")
    play = args.play or not out_path
    text = speakable_text(raw)
    if not text:
        emit("final", "silent")
        return 0
    chunks = split_sentences(text)
    if not chunks:
        emit("final", "silent")
        return 0
    original_parent = os.getppid()
    # A terminated helper (the host agent cancelled speech) must stop its
    # player too, instead of letting buffered audio finish.
    def _terminated(_signum, _frame):
        raise SystemExit(143)
    signal.signal(signal.SIGTERM, _terminated)
    tts = make_tts(files)
    wav_out = None
    wrote_audio = False
    emitted_ready = False
    proc = None
    try:
        for chunk in chunks:
            if _parent_gone(original_parent):
                break
            audio = tts.generate(chunk, sid=args.sid, speed=args.speed)
            if len(audio.samples) == 0:
                continue
            pcm = to_pcm16(audio.samples)
            if out_path and wav_out is None:
                wav_out = wave.open(out_path, "wb")
                wav_out.setnchannels(1)
                wav_out.setsampwidth(2)
                wav_out.setframerate(audio.sample_rate)
            if wav_out is not None:
                wav_out.writeframes(pcm)
                wrote_audio = True
            if not play:
                if not emitted_ready:
                    emitted_ready = True
                    emit("ready", f"chunks={len(chunks)}\tplayer=file")
                continue
            if proc is None:
                argv = player_argv(args.player, audio.sample_rate)
                proc = subprocess.Popen(argv, stdin=subprocess.PIPE,
                                        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
                emitted_ready = True
                emit("ready", f"chunks={len(chunks)}\tplayer={os.path.basename(argv[0])}")
            try:
                proc.stdin.write(pcm)
                proc.stdin.flush()
            except (BrokenPipeError, OSError):
                # The player exited (a newer speak took over, or the user
                # stopped audio): stop synthesizing the rest.
                break
        if wav_out is not None:
            wav_out.close()
            wav_out = None
        if proc is not None:
            try:
                proc.stdin.close()
            except OSError:
                pass
            proc.wait()
            detail = ""
            if proc.stderr is not None:
                detail = proc.stderr.read().decode("utf-8", "replace").strip()
                proc.stderr.close()
            # A killed/superseded player (exit >128 or negative) is not an
            # error; a genuine player failure is reported.
            if 0 < proc.returncode < 128 and detail:
                emit("error", "audio player failed: " + detail.splitlines()[-1])
                return 1
    finally:
        if wav_out is not None:
            try:
                wav_out.close()
            except Exception:  # noqa: BLE001
                pass
        if proc is not None and proc.poll() is None:
            try:
                proc.terminate()
                proc.wait(timeout=1)
            except Exception:  # noqa: BLE001
                try:
                    proc.kill()
                except Exception:  # noqa: BLE001
                    pass
    if out_path:
        emit("final", out_path if wrote_audio else "silent")
    elif proc is not None:
        emit("final", "spoken")
    else:
        emit("final", "quiet")
    return 0


def main():
    parser = argparse.ArgumentParser(description="Local small-model TTS for the host agent")
    sub = parser.add_subparsers(dest="mode")
    speak = sub.add_parser("speak")
    speak.add_argument("text", nargs="?")
    speak.add_argument("--models", default="")
    speak.add_argument("--sid", type=int, default=0)
    speak.add_argument("--speed", type=float, default=1.0)
    speak.add_argument("--player", default="")
    speak.add_argument("--out", default="")
    speak.add_argument("--play", action="store_true")
    check = sub.add_parser("check")
    check.add_argument("--models", default="")
    args = parser.parse_args()
    try:
        if args.mode == "speak":
            return cmd_speak(args)
        if args.mode == "check":
            return cmd_check(args)
        parser.print_help()
        return 2
    except Exception as exc:  # noqa: BLE001
        emit("error", str(exc))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
