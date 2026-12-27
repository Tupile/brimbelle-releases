from pathlib import Path
import re

# sendspin-cpp 0.10.0 port (source_sendspin.cpp). The library cannot be built
# on the host, so this pins what the port must and must not contain: the
# calls 0.9.0 removed, the forms 0.11.0 will remove, and the project rules
# that came with the move (identity in NVS, written from an internal stack).

ROOT = Path(__file__).resolve().parents[2]
SRC = (ROOT / "components/source_sendspin/source_sendspin.cpp").read_text()
YML = (ROOT / "main/idf_component.yml").read_text()
CMAKE = (ROOT / "CMakeLists.txt").read_text()
DEFAULTS = (ROOT / "sdkconfig.defaults").read_text()
STORE_PATH = ROOT / "components/source_sendspin/sendspin_store.cpp"
STORE = STORE_PATH.read_text() if STORE_PATH.exists() else ""

# Comments describe history and may name the old calls: test the code only.
CODE = re.sub(r"//[^\n]*", "", SRC)

failures = []


def check(ok, what):
    if not ok:
        failures.append(what)


check(re.search(r"sendspin/sendspin-cpp:\s*\n\s*version:\s*\"==0\.10\.0\"", YML),
      "idf_component.yml pins sendspin-cpp to ==0.10.0")

# Removed in 0.9.0, or deprecated and removed in 0.11.0.
for gone in ("send_text(", "update_state(", "cfg.client_id", "on_audio_write",
             "get_current_stream_params", "on_metadata("):
    check(gone not in CODE, "source_sendspin.cpp no longer uses " + gone)

for needed in ("set_unpaired_access_enabled(true)", "set_persistence_provider(",
               "on_audio_output(", "on_track_metadata(", "set_available("):
    check(needed in CODE, "source_sendspin.cpp uses " + needed)

# The task that runs client->loop() is where the library writes its blobs to
# NVS: a PSRAM stack there crashes on the flash write.
check(re.search(r"xTaskCreate\(\s*sendspin_task\b", CODE),
      "the sendspin task is created with xTaskCreate (internal stack)")
check(not re.search(r"xTaskCreateWithCaps\(\s*sendspin_task\b", CODE),
      "the sendspin task is not created with xTaskCreateWithCaps")

# start() runs in app_main: the first boot makes the key pair and writes it
# to NVS there. The default 3584 B main stack is too small for it.
check(re.search(r"^CONFIG_ESP_MAIN_TASK_STACK_SIZE=8192$", DEFAULTS, re.M),
      "sdkconfig.defaults sets the main task stack to 8192 B")

# The store commits each write: the library's commit() stays the default.
check("nvs_commit(" in STORE, "sendspin_store.cpp commits each write")

# The httpd stack is a library setting since 0.10.0: no local patch. 4 KB
# corrupted the LWIP select semaphore under load, so the value is pinned.
check(re.search(r"httpd_stack_size\s*=\s*8192\b", CODE),
      "the library's httpd task keeps an 8192 B stack")
check(not list((ROOT / "patches").glob("sendspin-cpp-*")),
      "no sendspin-cpp patch file is left in patches/")
check("patch -p1" not in CMAKE and "_ss_patch" not in CMAKE,
      "CMakeLists.txt no longer patches sendspin-cpp")

for f in failures:
    print("FAIL:", f)
assert not failures, "%d sendspin port check(s) failed" % len(failures)
print("sendspin_api: all tests passed")
