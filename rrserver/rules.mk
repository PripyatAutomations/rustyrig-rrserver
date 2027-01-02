# Private helper for first-install account hashing (password via stdin, never argv).
extra_build += bin/rrhashpass
extra_clean += bin/rrhashpass bin/rr-password-hash
bin/rrhashpass: rrserver/password.hash.c rrserver/rules.mk mk/compile.mk
	@mkdir -p bin
	@$(CC) $(CFLAGS) -o $@ $< -lrrprotocol -lrustyaxe $(LDFLAGS)

CFLAGS_RRSERVER += -pthread
CFLAGS_RRSERVER += $(shell pkg-config --cflags openssl gio-2.0)
LDFLAGS_RRSERVER += $(shell pkg-config --libs openssl gio-2.0) -lwslay
LDFLAGS_RRSERVER += -pthread -lm $(SERVER_EXPORT_FLAGS) $(shell pkg-config --libs sqlite3)
# Headless servers may operate radios/SDRs and serve audio without host
# PulseAudio or ALSA device discovery (GStreamer/fwdsp remains separate).
# Default preserves existing audio inventory and card profile behavior.
# Optional Pulse/ALSA modules provide all host-audio discovery and profiles.
# Preserve the old build knob for compatibility; server itself has no
# libpulse or libasound SDK or link dependency in either configuration.
RRSERVER_HOST_AUDIO ?= yes
# Core only loads the optional USB/ALSA notifier; it never links libudev.
CFLAGS_RRSERVER += $(shell pkg-config --cflags gmodule-2.0)
LDFLAGS_RRSERVER += $(shell pkg-config --libs gmodule-2.0)
# All production routing tone DSP is provided by the replaceable patchbay
# detector package. Standalone routing tests intentionally exercise only
# the pure routing document and use their own test-mode DSP fixture.
ifeq ($(filter clean distclean uninstall gmatrix-clean debclean,$(MAKECMDGOALS)),)
ifeq ($(shell pkg-config --exists librustyrig-patchbay && echo yes),)
$(error rrserver requires librustyrig-patchbay development SDK)
endif
endif
CFLAGS_RRSERVER += $(shell pkg-config --cflags librustyrig-patchbay)
CFLAGS_RRSERVER += -DRRPB_MODULE_DIR='"$(shell pkg-config --variable=moduledir librustyrig-patchbay)"'
LDFLAGS_RRSERVER += $(shell pkg-config --libs librustyrig-patchbay)
CFLAGS_RRSERVER += -DRRSERVER
rrserver := bin/rrserver
rrserver_objs += gpio.host.o gpio.blocks.o
rrserver_objs += cfg.files.o files.o objects.o serial.o gps.o hardware.o hardware.dummy.o cfg.radio.o backend.internal-parts.o cfg.gpio.o si5351.o hardware.si5351.o cfg.si5351.o
# GPIO SDK lives in rustyrig-server-gpiod.so. The daemon exports only the
# small host-provider registration ABI, no direct libgpiod dependency.
bins += ${rrserver}


rrserver_objs += acl.o
# Shared graph topology, validation and profile restore are linked from librustyrig.
rrserver_objs += amp.o			# Support for amplifiers and their control
rrserver_objs += atu.o			# Support for auto-tuners and their control
#rrserver_objs += au.o			 # core abstractions
#rrserver_objs += au.pcm5102.o           # Support for TI PCM5102 i2c DAC
rrserver_objs += au.recording.o		# support for recording session audio
rrserver_objs += audit.o		# Store LOG_AUDIT Log() messages in the audit_log db table
rrserver_objs += backend.o		# Interface to various backends
rrserver_objs += backend.instance.o	# Allocated backend instance lifecycle
USE_SBITX ?= false
ifeq ($(USE_SBITX),true)
CFLAGS_RRSERVER += -DRRSERVER_SBITX_LINKED=1
rrserver_objs += backend.sbitx.o sbitx.calibration.o
# Physical RF infrastructure is server-owned. No implicit actuator or TX
# authorization is performed by registering these modules.
rrserver_objs += antenna.switch.o rf.blocks.o rf.document.o rf.rotator.o rf.tuner.o
# Native sBitx family/planning helpers are staged separately from the
# existing hardware backend until control paths are reconciled.
rrserver_objs += sbitx.board.o sbitx.preflight.o sbitx.rx.o sbitx.rx-clock.o
rrserver_objs += sbitx.tx-filter.o sbitx.tx-sequence.o
endif
rrserver_objs += backend.internal.o	# Internal backend for server-owned physical radios
rrserver_objs += backend.register.o	# Build-selected backend type registration
rrserver_objs += backend.worker.o       # Per-instance hardware workers and main-thread completions
rrserver_objs += backend.yaesu.o	# Native FT-891 Yaesu CAT (no Hamlib dependency)
# flrig XML-RPC response parser is independent of the shared request writer and GIO transport.
# GLib GMarkup is the default; FLRIG_XML=libxml2 selects the optional parser.
FLRIG_XML ?= glib
rrserver_objs += flrig.xml.glib.o
rrserver_objs += flrig.transport.o
rrserver_objs += backend.flrig.o
rrserver_objs += backend.tci.o
rrserver_objs += tci.listener.o
ifeq ($(FLRIG_XML),libxml2)
ifeq ($(shell pkg-config --exists libxml-2.0 && echo yes),)
$(error FLRIG_XML=libxml2 requires libxml2 development files)
endif
rrserver_objs += flrig.xml.libxml2.o
CFLAGS_RRSERVER += -DRR_FLRIG_XML_LIBXML2=1 $(shell pkg-config --cflags libxml-2.0)
LDFLAGS_RRSERVER += $(shell pkg-config --libs libxml-2.0)
else ifneq ($(FLRIG_XML),glib)
$(error Unknown FLRIG_XML=$(FLRIG_XML); choose glib or libxml2)
endif

rrserver_objs += bridge.access.o
rrserver_objs += bridge.hints.o
rrserver_objs += bridge.manager.o
rrserver_objs += cfg.acl.o
rrserver_objs += cfg.peer.o		# Peer configuration sections
rrserver_objs += cfg.rig.o		# Named rig configuration sections/views
rrserver_objs += cfg.rtp.o
rrserver_objs += channels.o		# Channel Memories
rrserver_objs += console.o		# Console support
rrserver_objs += database.o		# sqlite3 database stuff
rrserver_objs += database.accounting.o
rrserver_objs += database.privileges.o
rrserver_objs += database.rooms.o
rrserver_objs += room.modes.o # Independent IRC-style moderated chat/voice privileges
rrserver_objs += database.users.o
rrserver_objs += defconfig.o		# Default configuration
rrserver_objs += events.o		# Our event hooks
rrserver_objs += events.admin.o
rrserver_objs += audio.routing.o   # Server-side RX graph routes
rrserver_objs += sdr.local.o      # Local RTL-SDR worker, persistent config and 16k slice PCM
rrserver_objs += hardware.watch.o # Core reconciliation; optional libudev notifications live in rrserver-udev.so
rrserver_objs += events.quota.o
rrserver_objs += events.rig.o
rrserver_objs += events.rooms.o
rrserver_objs += events.users.o
rrserver_objs += faults.o		# Fault management/alerting
rrserver_objs += filters.o		# Support for managing BPF/LPF/HPF

###########################
# GUI on the radio itself #
###########################
#rrserver_objs += gui.o			# Support for a GUI on the OLED/Nextion (NYI)
#rrserver_objs += gui.fb.o		# Virtual framebuffer for GUI (NYI)
#rrserver_objs += gui.nextion.o		# Nextion display support (NYI)
###########################
rrserver_objs += gpio.o			# GPIO controls
rrserver_objs += hostlog.o		# Stream host Log() lines to FLAG_SYSLOG clients as binframes
rrserver_objs += help.o			# support for help menus from filesystem, if available
# User-agent bans are owned by librrprotocol (shared HTTP/native TLS policy).
rrserver_objs += i2c.o			# Support for i2c bus devices
rrserver_objs += identity.o
rrserver_objs += mesh.seal.o # Persistent X25519 E2E sealed mesh transport
rrserver_objs += revocation.o
rrserver_objs += link.o		        # Authenticated server-link sessions
rrserver_objs += link.admin.o
rrserver_objs += link.mesh.o		# Shadow mesh adjacency and Dijkstra routing
rrserver_objs += link.native.o
rrserver_objs += link.tree.o		# Server-link tree admission and routing
rrserver_objs += mesh.auth.o
rrserver_objs += mesh.bootstrap.o
rrserver_objs += mesh.enroll.loader.o   # Optional pinned-HTTPS enrollment entry point
rrserver_objs += module.optional.o       # Resolve optional non-autoloaded helpers
rrserver_objs += receiver.http.o         # Shared directory transport interface
rrserver_objs += mesh.enroll.native.o
rrserver_objs += mesh.native.client.o
rrserver_objs += mesh.native.listener.o
rrserver_objs += mesh.wss.o
rrserver_objs += mesh.wss.http.o
rrserver_objs += main.o			# main loop
rrserver_objs += media.o		# media channel provisioning
rrserver_objs += media.direct.o
rrserver_objs += network.o		# Network management/config for embedded hosts
rrserver_objs += performance.o	        # Five-minute process and cluster-state statistics
rrserver_objs += protection.o		# Protection features
rrserver_objs += platform.backlight.o
rrserver_objs += platform.controls.o
rrserver_objs += ptt.o			# Push To Talk controls (GPIO, CAT, etc)
rrserver_objs += ionosonde.cache.o # Authenticated shared GIRO station snapshot cache
rrserver_objs += space.weather.cache.o # Shared NOAA space-weather observations
rrserver_objs += api.keys.o # Per-server private provider credentials
rrserver_objs += resource.catalog.o # Generic external-resource snapshot subscriptions and expiry-aware registry
rrserver_objs += resource.election.o # Pure authoritative resource fetch ranking/jitter policy
rrserver_objs += resource.source-trust.o # Enrollment-scoped authorization to accept external snapshots
rrserver_objs += receiver.directory.o
rrserver_objs += receiver.openwebrx.o
rrserver_objs += receiver.spyserver.o
rrserver_objs += receiver.public.o
# Standalone control-plane regression; not part of normal install/build or CI.
.PHONY: test-rrserver-rpc-pending
test-rrserver-rpc-pending:
	@mkdir -p "${BUILD_DIR}/rrserver"
	@${CC} ${CFLAGS} $(shell pkg-config --cflags glib-2.0 librustyrig) -Irrserver \
	   rrserver/rpc.pending.c rrserver/tests/rpc.pending.c \
	   $(shell pkg-config --libs glib-2.0 librustyrig) -o "${BUILD_DIR}/rrserver/test-rpc-pending"
	@"${BUILD_DIR}/rrserver/test-rpc-pending"

# OpenSSL-backed sealed-payload and key-identity regression tests.
# Production mesh now uses this primitive; tests remain explicit/opt-in.
.PHONY: test-rrserver-mesh-seal
test-rrserver-mesh-seal:
	@mkdir -p "${BUILD_DIR}/rrserver"
	@${CC} ${CFLAGS} $(shell pkg-config --cflags openssl glib-2.0) -Irrserver \
	   rrserver/mesh.seal.c rrserver/tests/mesh.seal.c \
	   $(shell pkg-config --libs openssl glib-2.0) -o "${BUILD_DIR}/rrserver/test-mesh-seal"
	@"${BUILD_DIR}/rrserver/test-mesh-seal"

rrserver_objs += rpc.pending.o # Bounded RPC request tracking, origin validation and deadlines
rrserver_objs += rpc.services.o # Registered per-origin authorized RPC services
rrserver_objs += message.routes.o # MESSAGE graph runtime, never an audio callback
rrserver_objs += relay.o
rrserver_objs += relay.catalog.o
rrserver_objs += relay.media.o
rrserver_objs += relay.sessions.o
rrserver_objs += relay.users.o
rrserver_objs += rig.compat.o		# Default-rig cat.state adapter
rrserver_objs += rig.properties.o	# Per-rig typed property state/control
rrserver_objs += rig.registry.o		# UUID-addressed runtime rig collection
rrserver_objs += rig.rooms.o		# Per-rig room and media bindings
rrserver_objs += rx.slice.o		# shared canonical RX slice identities
rrserver_objs += supervision.o
rrserver_objs += thermal.o		# Thermal management
rrserver_objs += timer.o		# Timers support
rrserver_objs += timer.clocktick.o	# Our 1hz timer
rrserver_objs += usage.o
rrserver_objs += unwind.o		# Support for stack unwinding on crashes
rrserver_objs += util.vna.o
rrserver_objs += waterfall.o		# support for sending a waterfall
rrserver_objs += webcam.o		# Support for v4l2 webcam on linux

# Application-owned handlers moved out of standalone librrprotocol.
rrserver_objs += srv.auth.o
rrserver_objs += srv.auth.passdb.o
rrserver_objs += srv.chat.error.o
rrserver_objs += srv.chat.o
rrserver_objs += srv.chat.whois.o
rrserver_objs += srv.client.o
rrserver_objs += srv.http.listeners.o
rrserver_objs += srv.http.o
rrserver_objs += srv.ptt.disconnect.o
rrserver_objs += srv.ping.o
rrserver_objs += srv.rigctl.o
rrserver_objs += srv.send.o
rrserver_objs += srv.session.o

# Protocol-facing application components, not shared library code.
rrserver_objs += http.api.o
rrserver_objs += http.bans.o
rrserver_objs += ws.mediachan.o

# Catalog fetching and SPKI-pinned mesh enrollment both use the
# shared RustyAxe HTTP service. Server core and helpers link no libcurl.
USE_DIRECTORY_HTTP ?= true
USE_MESH_ENROLL ?= true
ifneq ($(filter-out true false,$(USE_DIRECTORY_HTTP) $(USE_MESH_ENROLL)),)
$(error USE_DIRECTORY_HTTP and USE_MESH_ENROLL must be true or false)
endif
ifeq ($(USE_DIRECTORY_HTTP),true)
bins += bin/rrserver-directory-http.so
${BUILD_DIR}/rrserver/module.directory-http.o: CFLAGS_RRSERVER += -fPIC $(shell pkg-config --cflags librustyaxe)
bin/rrserver-directory-http.so: ${BUILD_DIR}/rrserver/module.directory-http.o
	@mkdir -p bin
	@$(CC) $(LIB_LDFLAGS) -o $@ $< $(shell pkg-config --libs librustyaxe) $(LDFLAGS)
endif
ifeq ($(USE_MESH_ENROLL),true)
bins += bin/rrserver-mesh-enroll.so
${BUILD_DIR}/rrserver/mesh.enroll.o: CFLAGS_RRSERVER += -fPIC $(shell pkg-config --cflags librustyaxe)
bin/rrserver-mesh-enroll.so: ${BUILD_DIR}/rrserver/mesh.enroll.o
	@mkdir -p bin
	@$(CC) $(LIB_LDFLAGS) -o $@ $< $(shell pkg-config --libs librustyaxe) $(LDFLAGS)
endif
extra_clean += ${BUILD_DIR}/rrserver/module.directory-http.o ${BUILD_DIR}/rrserver/mesh.enroll.o
extra_clean += bin/rrserver-directory-http.so bin/rrserver-mesh-enroll.so

# Optional read-only libudev hotplug notifier. All device access,
# inventory and configuration remain in rrserver/rrsdr, not this module.
# A missing plugin falls back to periodic USB/audio reconciliation.
USE_UDEV ?= $(shell pkg-config --exists libudev && echo true || echo false)
ifeq ($(USE_UDEV),true)
bins += bin/rrserver-udev.so
extra_clean += $(BUILD_DIR)/rrserver/hardware.udev.o bin/rrserver-udev.so
$(BUILD_DIR)/rrserver/hardware.udev.o: rrserver/hardware.udev.c
	@mkdir -p $(dir $@)
	@$(CC) $(CFLAGS) $(shell pkg-config --cflags libudev glib-2.0) -fPIC -MMD -MP -c -o $@ $<
bin/rrserver-udev.so: $(BUILD_DIR)/rrserver/hardware.udev.o
	@mkdir -p bin
	@$(CC) $(LIB_LDFLAGS) -o $@ $< $(shell pkg-config --libs libudev glib-2.0) $(LDFLAGS)
endif

# A Hamlib-selected build links only the IPC proxy, never libhamlib.
ifeq ($(USE_HAMLIB),true)
# Keep registration in sync with the actual linked backend object, not a
# potentially stale generated build_config.h feature definition.
CFLAGS_RRSERVER += -DRRSERVER_HAMLIB_PROXY_LINKED=1
rrserver_objs += backend.hamlib-proxy.o
rrserver_objs += hamlib.transport.o     # Per-rig socketpair and process supervision
endif

# RustyScript provides the shared control graph and scripting host.
# Clean targets cannot assume that the development SDK is installed.
ifneq ($(filter clean distclean uninstall gmatrix-clean,$(MAKECMDGOALS)),)
RRSERVER_SCRIPT_SDK_READY := yes
else
RRSERVER_SCRIPT_SDK_READY := $(shell pkg-config --exists librustyscript && echo yes)
endif
ifeq ($(RRSERVER_SCRIPT_SDK_READY),yes)
rrserver_objs += script.o script.graph.o script.gpio.o
# RustyScript host and common bindings are supplied by librustyrig.
CFLAGS_RRSERVER += -DRR_HAVE_RUSTYSCRIPT $(shell pkg-config --cflags librustyscript 2>/dev/null)
RRSERVER_SCRIPT_LIBS := $(shell pkg-config --libs librustyscript 2>/dev/null)
# Check the actual linked runtime, not just the existence of librustyscript.pc.
# A stale .so can satisfy pkg-config but lack the required VM symbols.
.PHONY: rrserver-rustyscript-link-check
rrserver-rustyscript-link-check:
	@mkdir -p "$(BUILD_DIR)/rrserver"
	@printf '%s\n' '#include <librustyscript/control.graph.h>' 'extern void *rrs_vm_new(void); int main(void) { rr_control_graph_t *g=rr_control_graph_new(); rr_control_graph_free(g); return !rrs_vm_new(); }' | \
	   $(CC) $(CFLAGS) $(shell pkg-config --cflags librustyscript) -x c - -x none $(RRSERVER_SCRIPT_LIBS) $(LDFLAGS) -o "$(BUILD_DIR)/rrserver/.rustyscript-link-probe" || { \
	   echo 'ERROR: librustyscript runtime link failed; reinstall rebuilt librustyscript1 and librustyscript-dev'; \
	   echo 'pkg-config libs:'; pkg-config --libs librustyscript; exit 1; }
	@rm -rf "$(BUILD_DIR)/rrserver/.rustyscript-link-probe" "$(BUILD_DIR)/rrserver/.rustyscript-link-probe.dSYM"
bin/rrserver: | rrserver-rustyscript-link-check
else
$(error Installed librustyscript development package required for shared control graph)
endif

rrserver_real_objs := $(foreach x, ${rrserver_objs}, ${BUILD_DIR}/rrserver/${x})
extra_clean += ${rrserver_real_objs}

${BUILD_DIR}/rrserver/%.o: rrserver/%.c ${BUILD_HEADERS} GNUmakefile rrserver/rules.mk ${BUILD_DIR}/build_config.h ${OBJECT_ORDER_ONLY}
	@${RM} -f $@
	@mkdir -p $(shell dirname $@)
	@echo "[compile] $< => $@"
	@${CC} ${CFLAGS_RRSERVER} ${CFLAGS} ${CFLAGS_WARN} ${extra_cflags} -MMD -MP -MF $(@:.o=.d) -MT $@ -o $@ -c $< || exit 1

bin/rrserver: ${EEPROM_REQUIRED} ${BUILD_HEADERS} ${libmongoose} ${rrserver_real_objs} ${MASTER_DB}
	@echo "[link] $@ from $(words ${rrserver_real_objs}) objects"
	@echo "[gpio] server provider=optional rustyrig-server-gpiod.so"
	@${CC} $(SERVER_EXPORT_FLAGS) -o $@ ${rrserver_real_objs} $(RRSERVER_SCRIPT_LIBS) -lrustyaxe -lrrprotocol -lfwdspmgr ${LDFLAGS} ${LDFLAGS_RRSERVER} $(if $(filter true,$(USE_MONGOOSE)),-lmongoose,) || exit 2
	@ls -a1ls $@
	@file $@
	@size $@

rrserver-deps:

###########
# Modules #
###########
# Receiver adapters use the existing loadable-module lifecycle and event bus.
ifneq ($(OS),DARWIN)
gps_modules := bin/rrserver-gps-nmea.so
# The NMEA provider is core. GPSD is separately packaged and may be omitted.
USE_GPSD ?= true
ifneq ($(USE_GPSD),false)
gps_modules += bin/rrserver-gpsd.so
endif
bins += ${gps_modules}
bin/rrserver-gps-nmea.so: ${BUILD_DIR}/rrserver/module.gps-nmea.o
	@${CC} ${LIB_LDFLAGS} -o $@ $< -lrustyaxe -lrrprotocol ${LDFLAGS}
bin/rrserver-gpsd.so: ${BUILD_DIR}/rrserver/module.gpsd.o
	@${CC} ${LIB_LDFLAGS} -o $@ $< -lrustyaxe -lrrprotocol ${LDFLAGS}
extra_clean += ${BUILD_DIR}/rrserver/module.gps-nmea.o ${BUILD_DIR}/rrserver/module.gpsd.o ${gps_modules}

endif

# Hamlib compatibility module is opt-in at runtime; rrhamlib is a private executable.
# Never link libhamlib into rrserver.
ifeq (${USE_HAMLIB},true)
hamlib_module := bin/rrserver-hamlib.so
# A distinct CAT owner process; built alongside the optional legacy module.
bins += bin/rrhamlib
bin/rrhamlib: rrserver/rrhamlib.c rrserver/hamlib.ipc.h
	@mkdir -p bin
	@$(CC) $(CFLAGS) -pthread $(shell pkg-config --cflags hamlib) -o $@ rrserver/rrhamlib.c $(shell pkg-config --libs hamlib) $(LDFLAGS) -pthread
extra_clean += bin/rrhamlib
bins += ${hamlib_module}
${BUILD_DIR}/rrserver/backend.hamlib.o: CFLAGS_RRSERVER += $(shell pkg-config --cflags hamlib)
bin/rrserver-hamlib.so: ${BUILD_DIR}/rrserver/module.hamlib.o ${BUILD_DIR}/rrserver/backend.hamlib.o
	@${CC} ${LIB_LDFLAGS} -o $@ ${BUILD_DIR}/rrserver/module.hamlib.o ${BUILD_DIR}/rrserver/backend.hamlib.o -lrustyaxe -lrrprotocol $(shell pkg-config --libs hamlib) ${LDFLAGS}
endif
extra_clean += ${BUILD_DIR}/rrserver/backend.hamlib.o ${BUILD_DIR}/rrserver/module.hamlib.o bin/rrserver-hamlib.so

# Standalone preview/explicit hardware bring-up tool; no radio backend required.
ifneq ($(OS),DARWIN)
bins += bin/rr-dds-si5351
bin/rr-dds-si5351: ${BUILD_DIR}/rrserver/si5351-tool.o ${BUILD_DIR}/rrserver/si5351.o ${BUILD_DIR}/rrserver/hardware.si5351.o ${BUILD_DIR}/rrserver/hardware.o
	@${CC} -o $@ $(filter %.o,$^) -lrustyaxe ${LDFLAGS} || exit 1
extra_clean += ${BUILD_DIR}/rrserver/si5351-tool.o bin/rr-dds-si5351 bin/rr-si5351
endif

# Shared host-local GPIO provider registry (hardware SDK remains in the module).
${BUILD_DIR}/rrserver/gpio.host.o: rrgpio/host.c inc/rrgpio/host.h inc/rrgpio/provider.h
	@mkdir -p $(dir $@)
	@echo "[compile] $< => $@"
	@${CC} -I$(CURDIR)/inc ${CFLAGS_RRSERVER} ${CFLAGS} ${CFLAGS_WARN} -MMD -MP -MF $(@:.o=.d) -MT $@ -o $@ -c $<

# Compiler-generated dependency files must not be remade by implicit
# linking rules, and clean targets must never load them.
RRSERVER_DEPFILES := $(sort $(rrserver_real_objs:.o=.d) $(wildcard $(BUILD_DIR)/rrserver/*.d))
$(RRSERVER_DEPFILES): ;
ifneq ($(strip $(if $(MAKECMDGOALS),$(filter-out clean distclean debclean uninstall,$(MAKECMDGOALS)),all)),)
-include $(RRSERVER_DEPFILES)
endif
extra_clean += $(RRSERVER_DEPFILES)

# Native sBitx codec worker bring-up; ALSA SDK stays out of rrserver core.
ifeq ($(USE_SBITX),true)
ifneq ($(filter clean distclean uninstall debclean,$(MAKECMDGOALS)),)
else
ifeq ($(shell pkg-config --exists alsa && echo yes),)
$(error USE_SBITX=true requires the ALSA development SDK)
endif
endif
bins += bin/rrsbitx
bin/rrsbitx: rrserver/rrsbitx.c rrserver/sbitx.rx-dsp.c rrserver/sbitx.rx-dsp.h
	@mkdir -p bin
	@$(CC) $(CFLAGS) $(shell pkg-config --cflags alsa) -o $@ $(filter %.c,$^) $(shell pkg-config --libs alsa) -lm $(LDFLAGS)
endif
extra_clean += bin/rrsbitx

# Standalone deterministic capability election tests; opt-in only.
.PHONY: test-rrserver-resource-election
test-rrserver-resource-election:
	@mkdir -p "${BUILD_DIR}/rrserver"
	@${CC} ${CFLAGS} $(shell pkg-config --cflags glib-2.0) -Iinc \\
	   rrserver/resource.election.c rrserver/tests/resource.election.c \\
	   $(shell pkg-config --libs glib-2.0) -o "${BUILD_DIR}/rrserver/test-resource-election"
	@"${BUILD_DIR}/rrserver/test-resource-election"

# Explicit opt-in regression: legacy enrolled trust / preference override.
.PHONY: test-rrserver-resource-source-trust
test-rrserver-resource-source-trust:
	@mkdir -p "${BUILD_DIR}/rrserver"
	@${CC} ${CFLAGS} $(shell pkg-config --cflags sqlite3) -Iinc \\
	   rrserver/resource.source-trust.c rrserver/tests/resource.source-trust.c \\
	   $(shell pkg-config --libs sqlite3) -o "${BUILD_DIR}/rrserver/test-resource-source-trust"
	@"${BUILD_DIR}/rrserver/test-resource-source-trust"
