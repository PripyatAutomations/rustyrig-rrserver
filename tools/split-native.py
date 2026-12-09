#!/usr/bin/env python3
"""One-time source/package split from the RustyRig monorepo."""
import pathlib
import re
import sys

kind = sys.argv[1]
root = pathlib.Path(".")
client = kind == "client"
component = "rustyrig-client" if client else "rustyrig-rrserver"
profile = "rrclient" if client else "rrserver"
old = (root / "debian/control").read_text()
stanzas = re.split(r"\n\s*\n", old.strip())
keep = ({"rustyrig-client", "rustyrig-client-gtk", "gmatrix"}
        if client else
        {"rustyrig-server", "rustyrig-server-gpiod",
         "rustyrig-server-gpsd", "rustyrig-server-hamlib"})
selected = []
for stanza in stanzas:
    if stanza.startswith("Source:"):
        stanza = re.sub(r"^Source:\s*\S+", "Source: " + component, stanza, count=1)
        stanza = stanza.replace("https://github.com/PripyatAutomations/rustyrig-fw",
                                "https://github.com/PripyatAutomations/" + component)
        selected.append(stanza)
    elif stanza.startswith("Package:"):
        name = stanza.splitlines()[0].split(":", 1)[1].strip()
        if name in keep:
            stanza = stanza.replace("rustyrig-common (= ${binary:Version})",
                                    "rustyrig-common (>= 1.0.8)")
            stanza = stanza.replace("rustyrig-fwdsp (= ${binary:Version})",
                                    "rustyrig-fwdsp (>= 1.0.8)")
            selected.append(stanza)
(root / "debian/control").write_text("\n\n".join(selected) + "\n")
(root / "debian/changelog").write_text(
    component + " (1.1.0~split1) testing; urgency=medium\n\n"
    + "  * Split native " + kind + " from rustyrig-fw into an independently built source package.\n\n"
    + " -- Pripyat Automations <dangerousdevices@istabpeople.com>  "
    + "Tue, 08 Dec 2026 23:15:00 -0500\n"
)
(root / "debian/source").mkdir(parents=True, exist_ok=True)
(root / "debian/source/format").write_text("3.0 (native)\n")
makefile = root / "GNUmakefile"
s = makefile.read_text()
s = s.replace("include mk/json-config.mk\n",
              "include mk/json-config.mk\n"
              + "override BUILD_RRCLIENT := " + ("true" if client else "false") + "\n"
              + "override BUILD_RRSERVER := " + ("false" if client else "true") + "\n")
s = "PROFILE ?= " + profile + "\n" + s
makefile.write_text(s)
rules = root / "debian/rules"
s = rules.read_text()
s = s.replace("#!/usr/bin/make -f\n",
              "#!/usr/bin/make -f\nexport DEB_BUILD_PROFILES := pkg.rustyrig."
              + ("client-only" if client else "server-only") + "\n", 1)
rules.write_text(s)
if client:
    import shutil
    shutil.rmtree("rrserver", ignore_errors=True)
    shutil.rmtree("inc/rrserver", ignore_errors=True)
else:
    import shutil
    # Server still compiles these exact common graph sources until their
    # model/engine dependencies have moved into librustyrig.
    required = {"audio.pulse-profiles.c", "audio.engine.c", "audio.graph.c",
                "audio.route.model.c", "control.graph.codec.c"}
    for path in pathlib.Path("rrclient").iterdir():
        if path.name not in required:
            if path.is_dir():
                shutil.rmtree(path)
            else:
                path.unlink()
    # Retain inc/rrclient: these headers describe the shared graph ABI.
(root / "SPLIT.md").write_text(
    "# Source split\n\nThis repository was imported from rustyrig-fw/main.\n"
    "The old repository remains untouched until independent Debian builds pass.\n"
    "Shared graph sources that still have application dependencies are\n"
    "temporarily present in the native trees and are candidates for librustyrig.\n"
    "The new rustyrig-fw name is reserved for ESP32/STM32 firmware.\n"
)
print(component, "selected packages:", ", ".join(sorted(keep)))
