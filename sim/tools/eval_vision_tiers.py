#!/usr/bin/env python3
"""Vision-tier evaluation (docs/soc-prompts.md section 8, docs/testing.md).

Runs the same question set on the same frames through each inference path
and prints one Markdown table per path, so a change to the policy, the frames,
the model or the timing can be compared against a baseline:

    local   the SoC's own VLM (build with libcurl + --soc-vlm + llama-server)
    phone   the simulated phone (stub model, or its cloud engine with --cloud)
    cloud   the SoC's direct cloud model (--cloud claude/openai)

For every event the run log gives the tier, the decision trace line
("事件 N 交给 ...（策略 ...）"), the local model's cost line
("事件 N 图文模型[...]..."), when the reply landed, and the reply text.

    python3 sim/tools/eval_vision_tiers.py [--sim BIN] [--llama-server PATH]
        [--soc-vlm-url URL] [--cloud claude|openai] [--session BUNDLE.tar]
        [--paths local,phone,cloud] [--json OUT.json] [--keep-logs]

Without --session the script builds the vision_tiers bundle with
sim/tools/make_session.sh. A path whose prerequisites are missing is skipped
with a note (local without --soc-vlm-url or a llama-server, cloud without
ANTHROPIC_API_KEY / OPENAI_API_KEY).

The local path's reply text comes from the real 1B model on the host; its
timing is the target model's (ViT, prefill, decode), not the host's.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

ROUTE_RE = re.compile(r"\[\s*([0-9.]+)s\]\s+(\S+)\s+事件 (\d+) 交给 (.+?)（策略 (.*)）\s*$")
COST_RE = re.compile(r"事件 (\d+) 图文模型\[(\w+)\]：(.*)")
SHOW_RE = re.compile(r"\[\s*([0-9.]+)s\]\s+显示·SoC\s+(.*)")
REPORT_RE = re.compile(r"Agent：SoC 中模型 (\d+)，手机 (\d+)，云端 (\d+)，离线 (\d+)（(.*?)）")
LOCAL_REPORT_RE = re.compile(r"SoC 本地模型：请求 (\d+)，失败 (\d+)（其中 (\d+) 次由模拟回答代替）")


def build_session(path):
    script = os.path.join(ROOT, "sim", "tools", "make_session.sh")
    subprocess.run(["sh", script, path, "vision_tiers"], check=True,
                   stdout=subprocess.DEVNULL)


def parse(log):
    """Events in arrival order: id, tier, decision trace, cost, reply, time."""
    events = {}
    order = []
    for line in log.splitlines():
        m = ROUTE_RE.search(line)
        if m:
            t, tag, event_id, where, decision = m.groups()
            event_id = int(event_id)
            if event_id not in events:
                order.append(event_id)
                events[event_id] = {}
            events[event_id].update(tier=where.strip(), decision="策略 " + decision.strip(),
                                    routed_at=float(t), routed_tag=tag)
            continue
        m = COST_RE.search(line)
        if m:
            event_id, task, cost = m.groups()
            event_id = int(event_id)
            if event_id not in events:
                order.append(event_id)
                events[event_id] = {}
            events[event_id].update(task=task, cost=cost.strip())
            continue
        m = SHOW_RE.search(line)
        if m:
            t, text = m.groups()
            # The display shows the reply for the earliest routed event that
            # has none yet (answers land in route order; the wake-word prompt
            # and the listening card are not replies).
            if not text.startswith("聆听中") and not text.startswith("我在，请说"):
                for event_id in order:
                    e = events[event_id]
                    if e.get("routed_at", 1e18) <= float(t) and "reply" not in e:
                        e["reply"] = text.strip()
                        e["replied_at"] = float(t)
                        break
    report = REPORT_RE.search(log)
    local_report = LOCAL_REPORT_RE.search(log)
    summary = {}
    if report:
        summary["report"] = "Agent：SoC 中模型 {}，手机 {}，云端 {}，离线 {}（{}）".format(*report.groups())
    if local_report:
        summary["local"] = "请求 {}，失败 {}（其中 {} 次由模拟回答代替）".format(*local_report.groups())
    return [events[i] for i in order], summary


def run_path(name, args, session, workdir):
    """Runs one backend; returns parsed events or None when skipped."""
    cmd = [args.sim, "--session", session, "--fast", "--until", "28", "--seed", "1"]
    env = dict(os.environ)
    if name == "local":
        if args.soc_vlm_url:
            cmd += ["--soc-vlm", args.soc_vlm_url]
        elif args.llama_server and os.path.exists(args.llama_server):
            cmd += ["--soc-vlm", "--llama-server", args.llama_server]
        elif shutil.which("llama-server"):
            cmd += ["--soc-vlm"]
        else:
            print("skip local: no llama-server (pass --llama-server PATH or --soc-vlm-url URL)")
            return None
    elif name == "phone":
        cmd += ["--phone-sim", os.path.join(ROOT, "sim", "configs", "phone_day.json")]
        if args.phone_cloud:
            add_cloud(cmd, args)
    elif name == "cloud":
        if not add_cloud(cmd, args):
            return None
        cmd += ["--prefer", "cloud"]
    else:
        raise SystemExit("unknown path " + name)
    try:
        done = subprocess.run(cmd, env=env, cwd=ROOT, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, timeout=args.timeout)
    except subprocess.TimeoutExpired:
        print("skip {}: timed out after {} s".format(name, args.timeout))
        return None
    out = done.stdout or ""
    if done.returncode != 0:
        note = next((l for l in out.splitlines() if l.strip()), "")
        print("skip {}: exit {} ({})".format(name, done.returncode, note))
        return None
    log_path = os.path.join(workdir, name + ".log")
    with open(log_path, "w", encoding="utf-8") as f:
        f.write(out)
    events, summary = parse(out)
    return events, summary, log_path


def add_cloud(cmd, args):
    if args.cloud == "claude":
        if not os.environ.get("ANTHROPIC_API_KEY"):
            print("skip cloud: ANTHROPIC_API_KEY is not set")
            return False
        cmd += ["--cloud", "claude"]
        if os.environ.get("ANTHROPIC_MODEL"):
            cmd += ["--cloud-model", os.environ["ANTHROPIC_MODEL"]]
        if os.environ.get("ANTHROPIC_BASE_URL"):
            cmd += ["--cloud-url", os.environ["ANTHROPIC_BASE_URL"]]
    else:
        if not os.environ.get("OPENAI_API_KEY"):
            print("skip cloud: OPENAI_API_KEY is not set")
            return False
        cmd += ["--cloud", "openai"]
        if os.environ.get("OPENAI_MODEL"):
            cmd += ["--cloud-model", os.environ["OPENAI_MODEL"]]
    return True


def cell(text, limit=110):
    text = (text or "").replace("|", "\\|").replace("\n", " ")
    return text if len(text) <= limit else text[:limit - 1] + "…"


def print_table(name, events, summary):
    print("\n### {} — {}\n".format(name, summary.get("report", "no report")))
    if "local" in summary:
        print("SoC 本地模型：{}\n".format(summary["local"]))
    if not events:
        print("(no routed events)")
        return
    print("| 事件 | 交给 | 决策 | 任务/成本 | 耗时 | 回答 |")
    print("| --- | --- | --- | --- | --- | --- |")
    for event_id, e in enumerate(events, start=1):
        cost = e.get("cost", "")
        task = e.get("task", "")
        cost_cell = task + (" / " + cost if cost else "") if task else ""
        latency = ""
        if "routed_at" in e and "replied_at" in e:
            latency = "{:.2f} s".format(max(0.0, e["replied_at"] - e["routed_at"]))
        print("| {} | {} | {} | {} | {} | {} |".format(
            event_id, cell(e.get("tier")), cell(e.get("decision")), cell(cost_cell),
            latency, cell(e.get("reply"))))


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--sim", default=os.path.join(ROOT, "build-port", "wanyi_glasses_sim"),
                    help="simulator binary (needs libcurl for local/cloud)")
    ap.add_argument("--llama-server", default="", help="llama-server binary path")
    ap.add_argument("--soc-vlm-url", default="", help="use an already running VLM server")
    ap.add_argument("--cloud", choices=("claude", "openai"), default="claude")
    ap.add_argument("--phone-cloud", action="store_true",
                    help="the phone path also uses the cloud engine for its model")
    ap.add_argument("--session", default="", help="session bundle (default: build vision_tiers)")
    ap.add_argument("--paths", default="local,phone,cloud")
    ap.add_argument("--json", default="", help="write the parsed rows as JSON")
    ap.add_argument("--timeout", type=int, default=600, help="per-run timeout in seconds")
    ap.add_argument("--keep-logs", action="store_true", help="keep the raw simulator logs")
    args = ap.parse_args()

    workdir = tempfile.mkdtemp(prefix="eval_vision_tiers_")
    try:
        session = args.session
        if not session:
            session = os.path.join(workdir, "vision_tiers.tar")
            build_session(session)
        results = {}
        for name in [p.strip() for p in args.paths.split(",") if p.strip()]:
            outcome = run_path(name, args, session, workdir)
            if outcome is None:
                continue
            events, summary, log_path = outcome
            results[name] = {"events": events, "summary": summary, "log": log_path}
            print_table(name, events, summary)
        if args.json:
            for name, entry in results.items():
                entry.pop("log", None)
            with open(args.json, "w", encoding="utf-8") as f:
                json.dump(results, f, ensure_ascii=False, indent=2)
            print("\nwritten: " + args.json)
        if args.keep_logs:
            print("logs: " + workdir)
        else:
            shutil.rmtree(workdir, ignore_errors=True)
    except BaseException:
        shutil.rmtree(workdir, ignore_errors=True)
        raise


if __name__ == "__main__":
    main()
