// ota_client.cpp
// Regulus OTA client: subscribe ota/cmd, publish ota/status + ota/log
// Supports update_model (.mxq), update_app (.tar.gz), update_code (.tar.gz)

#include <MQTTClient.h>
#include <libfastjson/json.h>

#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <cstring>
#include <string>
#include <fstream>
#include <sstream>
#include <iostream>
#include <chrono>
#include <thread>
#include <sys/stat.h>
#include <unistd.h>

static const int QOS = 1;
static const int TIMEOUT_MS = 10000;

static std::string now_iso8601() {
  // lightweight ISO string (no timezone conversion)
  char buf[64];
  std::time_t t = std::time(nullptr);
  std::tm tm{};
  localtime_r(&t, &tm);
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d",
                tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                tm.tm_hour, tm.tm_min, tm.tm_sec);
  return std::string(buf);
}

static bool file_exists(const std::string& p) {
  struct stat st{};
  return (stat(p.c_str(), &st) == 0) && S_ISREG(st.st_mode);
}
static bool dir_exists(const std::string& p) {
  struct stat st{};
  return (stat(p.c_str(), &st) == 0) && S_ISDIR(st.st_mode);
}
static void ensure_dir(const std::string& p) {
  if (dir_exists(p)) return;
  // naive mkdir -p
  std::string cmd = "mkdir -p '" + p + "'";
  (void)std::system(cmd.c_str());
}

static std::string read_text(const std::string& path) {
  std::ifstream ifs(path);
  std::stringstream ss;
  ss << ifs.rdbuf();
  return ss.str();
}

static std::string sha256_file(const std::string& path) {
  // Use busybox/openssl/sha256sum if present; simplest: sha256sum
  std::string cmd = "sha256sum '" + path + "' 2>/dev/null | awk '{print $1}'";
  FILE* fp = popen(cmd.c_str(), "r");
  if (!fp) return "";
  char buf[256];
  std::string out;
  if (fgets(buf, sizeof(buf), fp)) out = buf;
  pclose(fp);
  // trim
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
  return out;
}

static int run_cmd(const std::string& cmd) {
  return std::system(cmd.c_str());
}

static std::string get_machine_id() {
  // Stable ID: /etc/machine-id preferred
  const char* paths[] = {"/etc/machine-id", "/var/lib/dbus/machine-id"};
  for (auto p : paths) {
    if (file_exists(p)) {
      std::string s = read_text(p);
      while (!s.empty() && (s.back()=='\n' || s.back()=='\r' || s.back()==' ')) s.pop_back();
      if (!s.empty()) return s;
    }
  }
  // fallback: hostname
  char hn[256]{0};
  if (gethostname(hn, sizeof(hn)-1) == 0) return std::string(hn);
  return "unknown-device";
}

struct Config {
  std::string cfg_path = "/mnt/sdcard/ota/ota_config.json";

  // mqtt (device connects to public:3333)
  std::string mqtt_host = "121.148.45.56";
  int mqtt_port = 3333;
  int status_interval_sec = 5;

  // http base url (public:1992)
  std::string http_base = "http://121.148.45.56:1992";

  // topics
  std::string t_cmd = "ota/cmd";
  std::string t_status = "ota/status";
  std::string t_log = "ota/log";

  // paths
  std::string ota_root = "/mnt/sdcard/ota";
  std::string model_dir = "/mnt/sdcard/ota/model";
  std::string code_dir  = "/mnt/sdcard/ota/code";   // unpack here
  std::string app_dir   = "/mnt/sdcard/ota";        // unpack as /mnt/sdcard/ota/SleepMon_vX.Y.Z

  // version info (reporting)
  std::string app_name = "SleepMon";
  std::string app_version = "unknown";
  std::string model_name = "unknown";
  std::string model_version = "unknown";
  std::string code_version = "unknown";
  std::string fw_version = "unknown";
};

static bool json_get_string(json_object* obj, const char* key, std::string& out) {
  json_object* v = nullptr;
  if (!json_object_object_get_ex(obj, key, &v) || !v) return false;
  const char* s = json_object_get_string(v);
  if (!s) return false;
  out = s;
  return true;
}
static bool json_get_int(json_object* obj, const char* key, int& out) {
  json_object* v = nullptr;
  if (!json_object_object_get_ex(obj, key, &v) || !v) return false;
  out = json_object_get_int(v);
  return true;
}

static bool load_config(Config& c) {
  if (!file_exists(c.cfg_path)) return false;

  std::string txt = read_text(c.cfg_path);
  json_object* root = json_tokener_parse(txt.c_str());
  if (!root) return false;

  // mqtt
  json_object* mqtt = nullptr;
  if (json_object_object_get_ex(root, "mqtt", &mqtt) && mqtt) {
    json_get_string(mqtt, "host", c.mqtt_host);
    json_get_int(mqtt, "port", c.mqtt_port);
    json_get_int(mqtt, "status_interval_sec", c.status_interval_sec);
  }

  // http (optional)
  json_object* http = nullptr;
  if (json_object_object_get_ex(root, "http", &http) && http) {
    std::string base;
    if (json_get_string(http, "base_url", base)) c.http_base = base;
  } else {
    // derive from mqtt host but fixed web 1992
    c.http_base = "http://" + c.mqtt_host + ":1992";
  }

  // app/model (reporting only)
  json_object* app = nullptr;
  if (json_object_object_get_ex(root, "app", &app) && app) {
    json_get_string(app, "name", c.app_name);
    json_get_string(app, "version", c.app_version);
  }
  json_object* model = nullptr;
  if (json_object_object_get_ex(root, "model", &model) && model) {
    json_get_string(model, "name", c.model_name);
    json_get_string(model, "version", c.model_version);
  }

  json_object_put(root);
  return true;
}

struct MqttCtx {
  MQTTClient client = nullptr;
  Config cfg;
  std::string device_id;
};

static void mqtt_publish(MqttCtx& m, const std::string& topic, const std::string& payload) {
  MQTTClient_message msg = MQTTClient_message_initializer;
  msg.payload = (void*)payload.c_str();
  msg.payloadlen = (int)std::strlen(payload.c_str());
  msg.qos = QOS;
  msg.retained = 0;

  MQTTClient_deliveryToken token;
  MQTTClient_publishMessage(m.client, topic.c_str(), &msg, &token);
  MQTTClient_waitForCompletion(m.client, token, TIMEOUT_MS);
}

static void publish_log(MqttCtx& m, const std::string& level, const std::string& message) {
  // JSON log
  json_object* o = json_object_new_object();
  json_object_object_add(o, "ts", json_object_new_string(now_iso8601().c_str()));
  json_object_object_add(o, "device_id", json_object_new_string(m.device_id.c_str()));
  json_object_object_add(o, "level", json_object_new_string(level.c_str()));
  json_object_object_add(o, "message", json_object_new_string(message.c_str()));
  std::string payload = json_object_to_json_string(o);
  mqtt_publish(m, m.cfg.t_log, payload);
  json_object_put(o);

  // local stdout
  std::fprintf(stdout, "[%s][%s] %s\n", level.c_str(), m.device_id.c_str(), message.c_str());
  std::fflush(stdout);
}

static void publish_status(MqttCtx& m) {
  json_object* o = json_object_new_object();
  json_object_object_add(o, "ts", json_object_new_string(now_iso8601().c_str()));
  json_object_object_add(o, "device_id", json_object_new_string(m.device_id.c_str()));
  json_object_object_add(o, "app_name", json_object_new_string(m.cfg.app_name.c_str()));
  json_object_object_add(o, "app_version", json_object_new_string(m.cfg.app_version.c_str()));
  json_object_object_add(o, "model_name", json_object_new_string(m.cfg.model_name.c_str()));
  json_object_object_add(o, "model_version", json_object_new_string(m.cfg.model_version.c_str()));
  json_object_object_add(o, "code_version", json_object_new_string(m.cfg.code_version.c_str()));
  json_object_object_add(o, "fw_version", json_object_new_string(m.cfg.fw_version.c_str()));

  std::string payload = json_object_to_json_string(o);
  mqtt_publish(m, m.cfg.t_status, payload);
  json_object_put(o);
}

static bool http_download(const std::string& url, const std::string& out_path) {
  // Use wget if available (busybox wget ok)
  // -T 15: timeout, -t 2: retries
  std::string cmd = "wget -T 15 -t 2 -O '" + out_path + "' '" + url + "' >/dev/null 2>&1";
  int rc = run_cmd(cmd);
  return (rc == 0);
}

static bool verify_sha256(const std::string& path, const std::string& expect) {
  if (expect.empty()) return true; // allow empty (not recommended)
  std::string got = sha256_file(path);
  return (!got.empty() && got == expect);
}

static bool apply_update_model(MqttCtx& m, const std::string& filename, const std::string& url, const std::string& sha256) {
  ensure_dir(m.cfg.model_dir);
  std::string tmp = m.cfg.model_dir + "/.download_" + filename;
  std::string final = m.cfg.model_dir + "/" + filename;

  publish_log(m, "INFO", "update_model download: " + url + " -> " + tmp);
  if (!http_download(url, tmp)) {
    publish_log(m, "ERROR", "update_model download failed");
    return false;
  }
  if (!verify_sha256(tmp, sha256)) {
    publish_log(m, "ERROR", "update_model sha256 mismatch");
    return false;
  }

  // atomic replace
  std::string cmd = "mv -f '" + tmp + "' '" + final + "'";
  if (run_cmd(cmd) != 0) {
    publish_log(m, "ERROR", "update_model rename(mv) failed");
    return false;
  }

  publish_log(m, "INFO", "update_model installed: " + final);

  // update config (optional): set model.name/version
  m.cfg.model_name = filename;
  // model_version is provided by server (filename often contains vX)
  // keep m.cfg.model_version as-is unless server sends version field separately
  return true;
}

static bool apply_unpack_tar(MqttCtx& m, const std::string& tmp_tar, const std::string& dest_dir) {
  ensure_dir(dest_dir);
  std::string cmd = "tar xzf '" + tmp_tar + "' -C '" + dest_dir + "' >/dev/null 2>&1";
  return (run_cmd(cmd) == 0);
}

static bool apply_update_app(MqttCtx& m, const std::string& filename, const std::string& url, const std::string& sha256, const std::string& version) {
  // Expect filename endswith .tar.gz
  std::string tmp = m.cfg.ota_root + "/.download_" + filename;
  publish_log(m, "INFO", "update_app download: " + url + " -> " + tmp);
  if (!http_download(url, tmp)) {
    publish_log(m, "ERROR", "update_app download failed");
    return false;
  }
  if (!verify_sha256(tmp, sha256)) {
    publish_log(m, "ERROR", "update_app sha256 mismatch");
    return false;
  }

  // Create versioned app dir: /mnt/sdcard/ota/SleepMon_vX.Y.Z
  std::string verdir = m.cfg.app_dir + "/SleepMon_v" + version;
  ensure_dir(verdir);

  if (!apply_unpack_tar(m, tmp, verdir)) {
    publish_log(m, "ERROR", "update_app unpack failed (tar)");
    return false;
  }

  // Switch symlink: /mnt/sdcard/ota/SleepMon_current -> verdir
  std::string link = m.cfg.app_dir + "/SleepMon_current";
  std::string cmd = "ln -sfn '" + verdir + "' '" + link + "'";
  (void)run_cmd(cmd);

  publish_log(m, "INFO", "update_app installed: " + verdir + " (symlink updated)");

  // Report version
  m.cfg.app_version = version;
  return true;
}

static bool apply_update_code(MqttCtx& m, const std::string& filename, const std::string& url, const std::string& sha256, const std::string& version) {
  std::string tmp = m.cfg.ota_root + "/.download_" + filename;
  publish_log(m, "INFO", "update_code download: " + url + " -> " + tmp);
  if (!http_download(url, tmp)) {
    publish_log(m, "ERROR", "update_code download failed");
    return false;
  }
  if (!verify_sha256(tmp, sha256)) {
    publish_log(m, "ERROR", "update_code sha256 mismatch");
    return false;
  }

  std::string verdir = m.cfg.code_dir + "/v" + version;
  ensure_dir(verdir);

  if (!apply_unpack_tar(m, tmp, verdir)) {
    publish_log(m, "ERROR", "update_code unpack failed (tar)");
    return false;
  }

  // Switch symlink: /mnt/sdcard/ota/code/current -> verdir
  std::string link = m.cfg.code_dir + "/current";
  std::string cmd = "ln -sfn '" + verdir + "' '" + link + "'";
  (void)run_cmd(cmd);

  publish_log(m, "INFO", "update_code installed: " + verdir + " (symlink updated)");

  m.cfg.code_version = version;
  return true;
}

static void handle_cmd(MqttCtx& m, const std::string& payload) {
  json_object* root = json_tokener_parse(payload.c_str());
  if (!root) {
    publish_log(m, "ERROR", "CMD parse failed (invalid JSON)");
    return;
  }

  std::string type, filename, url, sha256, version;
  json_get_string(root, "type", type);
  json_get_string(root, "filename", filename);
  json_get_string(root, "url", url);
  json_get_string(root, "sha256", sha256);
  json_get_string(root, "version", version);

  // optional target device_id filtering
  std::string target;
  json_get_string(root, "device_id", target);
  if (!target.empty() && target != m.device_id) {
    json_object_put(root);
    return;
  }

  publish_log(m, "INFO", "CMD received type=" + type + " file=" + filename + " url=" + url);

  bool ok = false;
  if (type == "update_model") {
    ok = apply_update_model(m, filename, url, sha256);
  } else if (type == "update_app") {
    if (version.empty()) version = "unknown";
    ok = apply_update_app(m, filename, url, sha256, version);
  } else if (type == "update_code") {
    if (version.empty()) version = "unknown";
    ok = apply_update_code(m, filename, url, sha256, version);
  } else {
    publish_log(m, "ERROR", "Unknown cmd type: " + type);
    ok = false;
  }

  publish_log(m, ok ? "INFO" : "ERROR", std::string("CMD result: ") + (ok ? "OK" : "FAIL"));
  publish_status(m);

  json_object_put(root);
}

static int on_msg(void* context, char* topicName, int topicLen, MQTTClient_message* message) {
  (void)topicLen;
  auto* m = (MqttCtx*)context;

  std::string payload;
  payload.assign((char*)message->payload, (size_t)message->payloadlen);

  handle_cmd(*m, payload);

  MQTTClient_freeMessage(&message);
  MQTTClient_free(topicName);
  return 1;
}

int main(int argc, char** argv) {
  MqttCtx m;
  m.device_id = get_machine_id();

  // config path override: ./ota_client --config /path
  for (int i=1; i<argc; ++i) {
    if (std::string(argv[i]) == "--config" && i+1 < argc) {
      m.cfg.cfg_path = argv[i+1];
      ++i;
    }
  }

  // default config then load
  load_config(m.cfg);

  ensure_dir(m.cfg.model_dir);
  ensure_dir(m.cfg.code_dir);

  std::string uri = "tcp://" + m.cfg.mqtt_host + ":" + std::to_string(m.cfg.mqtt_port);
  MQTTClient_create(&m.client, uri.c_str(), m.device_id.c_str(), MQTTCLIENT_PERSISTENCE_NONE, nullptr);
  MQTTClient_setCallbacks(m.client, &m, nullptr, on_msg, nullptr);

  MQTTClient_connectOptions conn_opts = MQTTClient_connectOptions_initializer;
  conn_opts.keepAliveInterval = 60;
  conn_opts.cleansession = 1;

  int rc = MQTTClient_connect(m.client, &conn_opts);
  if (rc != MQTTCLIENT_SUCCESS) {
    std::fprintf(stderr, "[ERROR] MQTT connect failed rc=%d uri=%s\n", rc, uri.c_str());
    return 2;
  }

  // subscribe cmd
  MQTTClient_subscribe(m.client, m.cfg.t_cmd.c_str(), QOS);

  publish_log(m, "INFO", "ota_client online device_id=" + m.device_id + " uri=" + uri);
  publish_status(m);

  // status loop
  while (true) {
    std::this_thread::sleep_for(std::chrono::seconds(m.cfg.status_interval_sec));
    publish_status(m);
  }

  // never
  MQTTClient_disconnect(m.client, 1000);
  MQTTClient_destroy(&m.client);
  return 0;
}
