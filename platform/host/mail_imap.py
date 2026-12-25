# Mail helper for LinuxOs::messaging: IMAP/SMTP over Python stdlib, so mail
# works without dws login or any vendor CLI. Reads the config from
# $WANYI_MAIL_CONFIG or ~/.wanyi-host/mail.json:
#   {
#     "imap": {"host": "...", "port": 993, "ssl": true, "user": "...", "password": "..."},
#     "smtp": {"host": "...", "port": 465, "ssl": true, "starttls": false,
#              "user": "...", "password": "..."},
#     "from": "me@example.com"
#   }
# Usage: python3 mail_imap.py <config> <unread|recent|search|read|send> [args...]
import email
import email.header
import email.utils
import imaplib
import json
import os
import smtplib
import sys
from email.mime.text import MIMEText

LIMIT_BYTES = 1500


def clip(text, limit=LIMIT_BYTES):
    if len(text) <= limit:
        return text
    return text[:limit] + "..."


def decode(s):
    if s is None:
        return ""
    parts = email.header.decode_header(s)
    out = []
    for chunk, enc in parts:
        if isinstance(chunk, bytes):
            out.append(chunk.decode(enc or "utf-8", "replace"))
        else:
            out.append(chunk)
    return "".join(out)


def imap_session(cfg):
    imap_cfg = cfg.get("imap") or {}
    host = imap_cfg.get("host") or ""
    user = imap_cfg.get("user") or cfg.get("from") or ""
    password = imap_cfg.get("password") or ""
    if not host or not user or not password:
        raise RuntimeError("mail.json missing imap.host/user/password")
    port = int(imap_cfg.get("port") or 993)
    ssl = imap_cfg.get("ssl", True)
    if ssl:
        conn = imaplib.IMAP4_SSL(host, port, timeout=15)
    else:
        conn = imaplib.IMAP4(host, port, timeout=15)
    conn.login(user, password)
    return conn


def header_text(msg, name):
    return decode(msg.get(name))


def fetch_headers(conn, uids):
    lines = []
    for uid in uids:
        typ, data = conn.uid("FETCH", uid, "(RFC822.HEADER)")
        if typ != "OK" or not data:
            continue
        raw = None
        for part in data:
            if isinstance(part, tuple) and len(part) >= 2:
                raw = part[1]
                break
        if raw is None:
            continue
        msg = email.message_from_bytes(raw)
        subject = header_text(msg, "Subject") or "(no subject)"
        sender = header_text(msg, "From")
        date = header_text(msg, "Date")
        line = subject
        if sender:
            line += " - " + sender
        if date:
            line += " (" + date + ")"
        line += " id:" + str(uid)
        lines.append(line)
    return "\n".join(lines)


def cmd_unread(conn, cfg, limit):
    typ, data = conn.uid("SEARCH", None, "UNSEEN")
    if typ != "OK":
        raise RuntimeError("IMAP search failed: " + str(data))
    uids = (data[0] or b"").split()
    uids = [u.decode() for u in uids[-int(limit):]]
    if not uids:
        return "(no unread mail)"
    return fetch_headers(conn, list(reversed(uids)))


def cmd_recent(conn, cfg, limit):
    typ, data = conn.uid("SEARCH", None, "ALL")
    if typ != "OK":
        raise RuntimeError("IMAP search failed: " + str(data))
    uids = (data[0] or b"").split()
    uids = [u.decode() for u in uids[-int(limit):]]
    if not uids:
        return "(mailbox is empty)"
    return fetch_headers(conn, list(reversed(uids)))


def cmd_search(conn, cfg, query, limit):
    # Accept simple KQL-like forms: subject:X, from:X, else full text.
    q = query.strip()
    if q.lower().startswith("subject:"):
        criteria = '(HEADER Subject "%s")' % q[8:].replace('"', ' ')
    elif q.lower().startswith("from:"):
        criteria = '(HEADER From "%s")' % q[5:].replace('"', ' ')
    else:
        criteria = '(TEXT "%s")' % q.replace('"', ' ')
    typ, data = conn.uid("SEARCH", None, criteria)
    if typ != "OK":
        # Some servers reject quoted TEXT; try raw text search.
        typ, data = conn.uid("SEARCH", None, "TEXT", q.split())
    if typ != "OK":
        raise RuntimeError("IMAP search failed: " + str(data))
    uids = (data[0] or b"").split()
    uids = [u.decode() for u in uids[-int(limit):]]
    if not uids:
        return "(no matching mail)"
    return fetch_headers(conn, list(reversed(uids)))


def body_text(msg):
    if msg.is_multipart():
        for part in msg.walk():
            ctype = part.get_content_type()
            if ctype == "text/plain":
                payload = part.get_payload(decode=True) or b""
                return payload.decode(part.get_content_charset() or "utf-8", "replace")
        for part in msg.walk():
            if part.get_content_type() == "text/html":
                payload = part.get_payload(decode=True) or b""
                return payload.decode(part.get_content_charset() or "utf-8", "replace")
        return ""
    payload = msg.get_payload(decode=True) or b""
    return payload.decode(msg.get_content_charset() or "utf-8", "replace")


def cmd_read(conn, cfg, uid):
    typ, data = conn.uid("FETCH", uid, "(RFC822)")
    if typ != "OK" or not data:
        raise RuntimeError("no mail with id " + str(uid))
    raw = None
    for part in data:
        if isinstance(part, tuple) and len(part) >= 2:
            raw = part[1]
            break
    if raw is None:
        raise RuntimeError("no mail with id " + str(uid))
    msg = email.message_from_bytes(raw)
    subject = header_text(msg, "Subject")
    sender = header_text(msg, "From")
    date = header_text(msg, "Date")
    out = "Subject: %s\nFrom: %s\nDate: %s\n\n%s" % (
        subject, sender, date, clip(body_text(msg).strip()))
    return out


def cmd_send(cfg, to, subject, content):
    smtp_cfg = cfg.get("smtp") or {}
    host = smtp_cfg.get("host") or ""
    user = smtp_cfg.get("user") or cfg.get("from") or ""
    password = smtp_cfg.get("password") or ""
    sender = cfg.get("from") or user
    if not host or not user or not password or not sender:
        raise RuntimeError("mail.json missing smtp.host/user/password/from")
    port = int(smtp_cfg.get("port") or 465)
    msg = MIMEText(content, "plain", "utf-8")
    msg["Subject"] = subject
    msg["From"] = sender
    msg["To"] = to
    use_ssl = smtp_cfg.get("ssl", True)
    if use_ssl:
        server = smtplib.SMTP_SSL(host, port, timeout=15)
    else:
        server = smtplib.SMTP(host, port, timeout=15)
        if smtp_cfg.get("starttls", True):
            server.starttls()
    try:
        server.login(user, password)
        server.send_message(msg)
    finally:
        try:
            server.quit()
        except Exception:
            pass
    return "mail sent to " + to


def main():
    if len(sys.argv) < 3:
        print("usage: mail_imap.py <config> <unread|recent|search|read|send> [args...]")
        return 2
    config_path, command = sys.argv[1], sys.argv[2]
    args = sys.argv[3:]
    try:
        with open(config_path, encoding="utf-8") as f:
            cfg = json.load(f)
    except Exception as exc:  # noqa: BLE001
        print("mail config error: " + str(exc))
        return 1
    try:
        if command == "send":
            if len(args) < 3:
                print("usage: mail send <to> | <subject> | <content>")
                return 2
            print(cmd_send(cfg, args[0], args[1], args[2]))
            return 0
        conn = imap_session(cfg)
        try:
            conn.select("INBOX", readonly=True)
            if command == "unread":
                print(cmd_unread(conn, cfg, args[0] if args else "5"))
            elif command == "recent":
                print(cmd_recent(conn, cfg, args[0] if args else "5"))
            elif command == "search":
                print(cmd_search(conn, cfg, " ".join(args), "8"))
            elif command == "read":
                print(cmd_read(conn, cfg, args[0]))
            else:
                print("unknown mail command: " + command)
                return 2
            return 0
        finally:
            try:
                conn.logout()
            except Exception:
                pass
    except Exception as exc:  # noqa: BLE001
        print("mail failed: " + str(exc))
        return 1


if __name__ == "__main__":
    sys.exit(main())
