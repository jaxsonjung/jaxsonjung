# ota_web.py
# Host PC OTA server: Web(1992) + MQTT(local 1883) + public clients via 3333 forwarding
# Features: upload(kind enforced), list files, download, deploy commands, device monitor, logs

from flask import Flask, request, jsonify, send_from_directory, render_template
from werkzeug.utils import secure_filename
import os
import json
import threading
import hashlib
from datetime import datetime
import paho.mqtt.client as mqtt

APP = Flask(__name__)

BASE_DIR = os.path.abspath(os.path.dirname(__file__))
UPLOAD_DIR = os.path.join(BASE_DIR, "uploads")
META_PATH = os.path.join(BASE_DIR, "uploads_meta.json")

os.makedirs(UPLOAD_DIR, exist_ok=True)

# ====== CONFIG (host side) ======
WEB_BIND = "0.0.0.0"
WEB_PORT = 1992

# Broker is running on host:1883 (mosquitto). Devices connect via public 3333 forwarding.
MQTT_HOST = "127.0.0.1"
MQTT_PORT = 1883

TOPIC_CMD = "ota/cmd"
TOPIC_STATUS = "ota/status"
TOPIC_LOG = "ota/log"

PUBLIC_BASE_URL = "http://121.148.45.56:1992"  # download URL base seen by devices

# ====== in-memory state ======
devices = {}   # device_id -> latest status dict
logs = {}      # device_id -> list of log entries (ring)
LOG_KEEP = 500

_lock = threading.Lock()


def now_iso():
    """Return current time in ISO format"""
    return datetime.now().strftime("%Y-%m-%dT%H:%M:%S")


def sha256_file(path: str) -> str:
    """Calculate SHA256 hash of a file"""
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(1024 * 1024)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def load_meta():
    """Load metadata from JSON file"""
    if os.path.exists(META_PATH):
        with open(META_PATH, "r", encoding="utf-8") as f:
            return json.load(f)
    return {}


def save_meta(meta):
    """Save metadata to JSON file"""
    with open(META_PATH, "w", encoding="utf-8") as f:
        json.dump(meta, f, ensure_ascii=False, indent=2)


def meta_list_files():
    """List all uploaded files with metadata"""
    meta = load_meta()
    out = []
    for fn, info in meta.items():
        p = os.path.join(UPLOAD_DIR, fn)
        if not os.path.isfile(p):
            continue
        out.append({
            "filename": fn,
            "kind": info.get("kind", "unknown"),
            "version": info.get("version", ""),
            "sha256": info.get("sha256", ""),
            "size": os.path.getsize(p),
            "uploaded_at": info.get("uploaded_at", ""),
        })
    # latest first
    out.sort(key=lambda x: x.get("uploaded_at", ""), reverse=True)
    return out


def mqtt_publish(topic: str, payload: dict):
    """Publish MQTT message"""
    client.publish(topic, json.dumps(payload, ensure_ascii=False), qos=1, retain=False)


# ====== MQTT callbacks ======
def on_connect(c, userdata, flags, rc):
    """MQTT connection callback"""
    c.subscribe(TOPIC_STATUS, qos=1)
    c.subscribe(TOPIC_LOG, qos=1)
    print(f"[MQTT] connected rc={rc} sub={TOPIC_STATUS},{TOPIC_LOG}")


def on_message(c, userdata, msg):
    """MQTT message callback"""
    try:
        payload = msg.payload.decode("utf-8", errors="replace")
        data = json.loads(payload)
    except Exception:
        return

    if msg.topic == TOPIC_STATUS:
        did = data.get("device_id", "unknown")
        data["last_seen"] = now_iso()
        with _lock:
            devices[did] = data

    elif msg.topic == TOPIC_LOG:
        did = data.get("device_id", "unknown")
        with _lock:
            logs.setdefault(did, [])
            logs[did].append(data)
            if len(logs[did]) > LOG_KEEP:
                logs[did] = logs[did][-LOG_KEEP:]


# ====== Flask routes ======
@APP.get("/health")
def health():
    """Health check endpoint"""
    return jsonify({"ok": True, "service": "ota_web"})


@APP.get("/")
def index():
    """Main dashboard page"""
    files = meta_list_files()
    with _lock:
        devs = list(devices.values())
    devs.sort(key=lambda x: x.get("last_seen", ""), reverse=True)

    return render_template("index.html", files=files, devs=devs, base=PUBLIC_BASE_URL)


@APP.post("/api/upload")
def upload():
    """Upload file endpoint"""
    if "file" not in request.files:
        return jsonify({"ok": False, "error": "missing file"}), 400

    f = request.files["file"]
    kind = (request.form.get("kind") or "").strip()
    version = (request.form.get("version") or "").strip()

    if not kind or kind not in ("model", "app", "code"):
        return jsonify({"ok": False, "error": "kind must be model/app/code"}), 400

    if f.filename == "":
        return jsonify({"ok": False, "error": "empty filename"}), 400

    filename = secure_filename(f.filename)
    save_path = os.path.join(UPLOAD_DIR, filename)
    f.save(save_path)

    # kind-based validation
    if kind == "model" and not filename.lower().endswith(".mxq"):
        os.remove(save_path)
        return jsonify({"ok": False, "error": "model must be .mxq"}), 400
    if kind in ("app", "code") and not filename.lower().endswith(".tar.gz"):
        os.remove(save_path)
        return jsonify({"ok": False, "error": "app/code must be .tar.gz"}), 400

    meta = load_meta()
    meta[filename] = {
        "kind": kind,
        "version": version,
        "sha256": sha256_file(save_path),
        "uploaded_at": now_iso(),
    }
    save_meta(meta)

    return jsonify({"ok": True, "filename": filename, "kind": kind, "version": version})


@APP.get("/download/<path:filename>")
def download(filename):
    """Download file endpoint for devices"""
    return send_from_directory(UPLOAD_DIR, filename, as_attachment=True)


@APP.get("/api/files")
def api_files():
    """Get list of uploaded files"""
    return jsonify({"ok": True, "files": meta_list_files()})


@APP.get("/api/devices")
def api_devices():
    """Get list of connected devices"""
    with _lock:
        return jsonify({"ok": True, "devices": list(devices.values())})


@APP.get("/api/logs")
def api_logs():
    """Get device logs"""
    did = (request.args.get("device_id") or "").strip()
    with _lock:
        if did:
            return jsonify({"ok": True, "device_id": did, "logs": logs.get(did, [])})
        # all (limited)
        out = []
        for k, v in logs.items():
            out.extend(v[-50:])
        out.sort(key=lambda x: x.get("ts", ""))
        return jsonify({"ok": True, "logs": out[-200:]})


@APP.post("/api/deploy")
def deploy():
    """Deploy update command to devices"""
    body = request.get_json(force=True)

    typ = (body.get("type") or "").strip()
    filename = (body.get("filename") or "").strip()
    version = (body.get("version") or "").strip()
    device_id = (body.get("device_id") or "").strip()

    if typ not in ("update_model", "update_app", "update_code"):
        return jsonify({"ok": False, "error": "invalid type"}), 400

    meta = load_meta()
    if filename not in meta:
        return jsonify({"ok": False, "error": "filename not found in meta"}), 404

    info = meta[filename]
    kind = info.get("kind", "")
    if typ == "update_model" and kind != "model":
        return jsonify({"ok": False, "error": "type update_model requires kind=model"}), 400
    if typ in ("update_app", "update_code") and kind not in ("app", "code"):
        return jsonify({"ok": False, "error": "type update_app/update_code requires kind=app/code"}), 400

    # sha/url
    sha = info.get("sha256", "")
    url = f"{PUBLIC_BASE_URL}/download/{filename}"

    cmd = {
        "type": typ,
        "filename": filename,
        "version": version,
        "url": url,
        "sha256": sha,
        "ts": now_iso(),
    }
    if device_id:
        cmd["device_id"] = device_id

    mqtt_publish(TOPIC_CMD, cmd)

    # also store a server-side log entry
    with _lock:
        sid = device_id or "ALL"
        logs.setdefault(sid, [])
        logs[sid].append({
            "ts": now_iso(),
            "device_id": sid,
            "level": "INFO",
            "message": f"DEPLOY sent: {cmd}"
        })
        if len(logs[sid]) > LOG_KEEP:
            logs[sid] = logs[sid][-LOG_KEEP:]

    return jsonify({"ok": True, "cmd": cmd})


# ====== MQTT thread ======
client = mqtt.Client(client_id="ota-web", clean_session=True)


def mqtt_thread():
    """MQTT client thread"""
    client.on_connect = on_connect
    client.on_message = on_message
    client.connect(MQTT_HOST, MQTT_PORT, keepalive=60)
    client.loop_forever()


if __name__ == "__main__":
    t = threading.Thread(target=mqtt_thread, daemon=True)
    t.start()
    print(f"[OTA Web Server]")
    print(f"Web UI: http://0.0.0.0:{WEB_PORT}")
    print(f"MQTT: {MQTT_HOST}:{MQTT_PORT}")
    print(f"Public URL: {PUBLIC_BASE_URL}")
    APP.run(host=WEB_BIND, port=WEB_PORT, debug=False)
