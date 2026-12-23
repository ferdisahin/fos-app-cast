#!/usr/bin/env python3
"""Collect FOS Cast with everything it needs in a folder of its own: bundle.py OUT PROGRAM UXPLAY MIRACAST [PLUGIN…]"""
import glob, os, re, shutil, subprocess, sys
out, program, uxplay, miracast = sys.argv[1:5]
L = "/usr/lib/aarch64-linux-gnu"
plugins = "app audioconvert audioparsers audioresample coreelements jpeg level libav mpegtsdemux playback png rtp rtpmanager udp typefindfunctions video4linux2 videoconvertscale videofilter videoparsersbad volume autodetect".split() + os.environ.get("EXTRA", "").split()
files = [f"{L}/gstreamer-1.0/libgst{p}.so" for p in plugins]
missing = [f for f in files if not os.path.exists(f)]
if missing: sys.exit("missing " + " ".join(missing))
files += glob.glob(f"{L}/gstreamer1.0/gstreamer-1.0/gst-plugin-scanner")
files += ["/lib/ld-linux-aarch64.so.1", program, uxplay, miracast]
files += [f for f in sys.argv[5:]]
done = set()
os.environ["LD_LIBRARY_PATH"] = "/opt/ffmpeg/lib" # See Dockerfile.
def put(path, target=None):
    target = out + (target or path)
    os.makedirs(os.path.dirname(target), exist_ok=True)
    shutil.copyfile(path, target)
    os.chmod(target, 0o755 if os.access(path, os.X_OK) or ".so" in path else 0o644)
def add(path, target=None):
    if path in done: return
    done.add(path)
    if path.startswith("/opt/ffmpeg/"): target = f"{L}/" + os.path.basename(path)
    put(path, target)
    names = subprocess.run(["ldd", path], capture_output=True, text=True).stdout
    if "not found" in names: sys.exit(path + ": " + names)
    for lib in re.findall(r"=> (/\S+)", names):
        add(lib.replace("/lib/", "/usr/lib/", 1) if lib.startswith("/lib/") else lib)
for f in files:
    if f == program: add(f, "/usr/bin/fos-screen")
    elif f == uxplay: add(f, "/usr/bin/uxplay")
    elif f == miracast: add(f, "/usr/bin/fos-miracast")
    elif f in sys.argv[5:]: add(f, f"{L}/gstreamer-1.0/" + os.path.basename(f))
    elif f.startswith("/lib/"): put(f, "/usr" + f)
    else: add(f)
for link, target in (("lib", "usr/lib"), ("bin", "usr/bin"), ("sbin", "usr/bin")): os.path.lexists(f"{out}/{link}") or os.symlink(target, f"{out}/{link}")
for d in ("dev", "proc", "sys", "tmp", "run", "data", "home"): os.makedirs(f"{out}/{d}", exist_ok=True)
# Which packages of Debian all this comes from, with their licences.
packages = set()
for f in [f for f in done if f not in (program, uxplay, miracast) and f not in sys.argv[5:] and not f.startswith("/opt/ffmpeg/")]:
    for name in (f, os.path.realpath(f), f.replace("/usr/lib/", "/lib/", 1)):
        found = subprocess.run(["dpkg", "-S", name], capture_output=True, text=True).stdout
        if found:
            packages |= {p.strip().split(":")[0] for line in found.splitlines() for p in line.rsplit(": ", 1)[0].split(",") if not line.startswith("diversion")}
            break
    else: sys.exit("no package has " + f)
for name in packages: put(f"/usr/share/doc/{name}/copyright") if os.path.exists(f"/usr/share/doc/{name}/copyright") else sys.exit("no licence of " + name)
shutil.copytree("/usr/share/common-licenses", out + "/usr/share/common-licenses", dirs_exist_ok=True)
for name in ("COPYING.GPLv2", "LICENSE.md", "copyright"): put("/opt/ffmpeg/" + name, "/usr/share/doc/ffmpeg/" + name)
versions = subprocess.run(["dpkg-query", "-W", "-f", "${Package} ${Version} source: ${source:Package} ${source:Version}\n", *sorted(packages)], capture_output=True, text=True).stdout
open(out + "/usr/share/doc/PACKAGES", "w").write(versions)
text = {"etc/passwd": "root:x:0:0::/:/bin/false\nweb:x:1000:1000::/data:/bin/false\n", "etc/group": "root:x:0:\nweb:x:1000:\n",
        "etc/nsswitch.conf": "passwd: files\ngroup: files\nhosts: files dns\n", "etc/hosts": "127.0.0.1 localhost\n", "etc/resolv.conf": "", "etc/asound.conf": "", "etc/machine-id": ""}
os.makedirs(out + "/etc", exist_ok=True)
for n, t in text.items(): open(f"{out}/{n}", "w").write(t)
