AM_CPPFLAGS = -I$(top_srcdir)/include "-DRESDIR=\"$(resdir)\""

if EMSCRIPTEN
# USE_LIBPNG selects the matching exception/longjmp port variant. A raw
# -lpng resolves the incompatible default archive before that variant.
override LIBS = $(filter-out -lpng,@LIBS@)
# fix https://github.com/emscripten-core/emscripten/issues/10061
# Full machine snapshots use a 256 KiB memory-handler table on the stack.
dosbox_x_LDFLAGS = -sSTACK_SIZE=4194304 -s DEFAULT_LIBRARY_FUNCS_TO_INCLUDE=['$$ERRNO_CODES']
endif

SUBDIRS = cpu debug dos fpu monitor gui hardware libs ints misc shell builtin platform aviwriter output agent

bin_PROGRAMS = dosbox-x

resdir = $(datarootdir)/dosbox-x

res_DATA = \
	../dosbox-x.reference.conf \
	../dosbox-x.reference.full.conf \
	../contrib/fonts/FREECG98.BMP \
	../contrib/fonts/wqy_11pt.bdf \
	../contrib/fonts/wqy_12pt.bdf \
	../contrib/fonts/Nouveau_IBM.ttf \
	../contrib/fonts/SarasaGothicFixed.ttf \
	../CHANGELOG

if HAVE_WINDRES
ico_stuff = winres.rc
endif

.rc.o:
	$(WINDRES) -o $@ $<

dosbox_x_SOURCES = dosbox.cpp nn_version.cpp $(ico_stuff)
BUILT_SOURCES = nn_build_info.h
CLEANFILES = nn_build_info.h
.PHONY: nn-build-info-force
nn_build_info.h: nn-build-info-force $(top_srcdir)/tools/generate_nn_build_info.py
	$(PYTHON_FOR_BUILD) "$(top_srcdir)/tools/generate_nn_build_info.py" --output "$@"
nn_version.$(OBJEXT): nn_build_info.h
dosbox_x_LDADD = debug/libdebug.a dos/libdos.a shell/libshell.a builtin/libbuiltin.a \
               ints/libints.a hardware/serialport/libserial.a hardware/parport/libparallel.a \
               libs/passthroughio/libpassthroughio.a gui/libgui.a monitor/libmonitor.a libs/gui_tk/libgui_tk.a hardware/libhardware.a \
	       cpu/libcpu.a hardware/reSID/libresid.a fpu/libfpu.a gui/libgui.a \
		   misc/libmisc.a output/liboutput.a hardware/mame/libmame.a libs/zmbv/libzmbv.a libs/decoders/internal/libopusint.a dos/libdos.a ints/libints.a agent/libagent.a 

if OS2
dosbox_x_LDADD += os2res.res

.rc.res:
	wrc $< -i=. -r $@
	
endif

# Browser HLS uses the capture command path too. Keep AVI/RIFF references
# resolved when screenshot/video capture is enabled in the WASM build.
dosbox_x_LDADD += aviwriter/libaviwriter.a

if C_GAMELINK
if !EMSCRIPTEN
SUBDIRS += gamelink
dosbox_x_LDADD +=  gamelink/libgamelink.a
endif
endif

if C_DIRECT3D
dosbox_x_LDADD += output/direct3d/liboutputdirect3d.a
endif

if C_METAL
dosbox_x_LDADD += $(METAL_LIBS)
endif

if C_XBRZ
if !EMSCRIPTEN
dosbox_x_LDADD += libs/xBRZ/libxbrz.a
endif
endif

if C_MT32
if !EMSCRIPTEN
dosbox_x_LDADD += libs/mt32/libmt32.a
endif
endif

if !EMSCRIPTEN
dosbox_x_LDADD += libs/fluidsynth/libfluidsynth.a
endif

if DUKTAPE
dosbox_x_LDADD += -lduktape
endif

if C_MONITOR
SUBDIRS += monitor
#dosbox_x_LDADD += monitor/libmonitor.a
endif

if EMSCRIPTEN
dosbox_x_js:
	cp dosbox-x dosbox-x.js


dosbox_x_js_install:
	sudo cp -v dosbox-x.js dosbox-x.wasm /var/www/html/em/
endif

EXTRA_DIST = winres.rc ../contrib/icons/dosbox-x.ico os2res.rc

# Ensure the macOS universal executables are correctly removed when cleaning
distclean-local:
	rm -f dosbox-x-arm64 dosbox-x-x86_64

if !EMSCRIPTEN
nodist_noinst_DATA = nn-capabilities.json
CLEANFILES += nn-capabilities.json
nn-capabilities.json: $(top_srcdir)/nukemnet/nn-capabilities.json
	cp "$(top_srcdir)/nukemnet/nn-capabilities.json" "$@"

# Build the companion explicitly with build-browsernet.sh. Install it alongside
# the executable only when present, preserving builds on platforms without Rust.
install-exec-hook:
	$(INSTALL_DATA) "$(builddir)/nn-capabilities.json" "$(DESTDIR)$(bindir)/nn-capabilities.json"
	@for library in libdosbox_nn_browsernet.so libdosbox_nn_browsernet.dylib dosbox_nn_browsernet.dll dosbox-nn-signaling dosbox-nn-signaling.exe; do \
	  if test -f "$(builddir)/$$library"; then \
	    $(MKDIR_P) "$(DESTDIR)$(bindir)" || exit $$?; \
	    $(INSTALL_PROGRAM) "$(builddir)/$$library" "$(DESTDIR)$(bindir)/$$library" || exit $$?; \
	  fi; \
	done
endif
