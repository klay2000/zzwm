CC      = cc
CFLAGS  = -O2 -Wall -Wextra -std=c99
U       = utility-apps
PREFIX  = /usr/local
BINDIR  = $(DESTDIR)$(PREFIX)/bin
XSESSIONSDIR = $(DESTDIR)/usr/share/xsessions

.PHONY: all clean install uninstall reload

all: zzwm zzwm-run zzwm-bar zzwm-help

zzwm: zzwm.c config.h appearance.h
	$(CC) $(CFLAGS) -o $@ $< -lX11 -lXrender -lXcomposite -lXdamage -lXfixes -lXi -lXpresent -lXrandr -lm

zzwm-run: $(U)/runner.c appearance.h
	$(CC) $(CFLAGS) -o $@ $< -lX11

zzwm-bar: $(U)/statusbar.c appearance.h config.h
	$(CC) $(CFLAGS) -o $@ $< -lX11

zzwm-help: $(U)/help.c appearance.h config.h
	$(CC) $(CFLAGS) -o $@ $< -lX11

clean:
	rm -f zzwm zzwm-run zzwm-bar zzwm-help

install: all
	install -d $(BINDIR)
	install -m755 zzwm zzwm-run zzwm-bar zzwm-help startZZWM.sh $(BINDIR)
	install -d $(XSESSIONSDIR)
	install -m644 zzwm.desktop $(XSESSIONSDIR)

# rebuild, install, and hot-restart the running zzwm in place (windows survive)
reload: install
	pkill -USR1 -x zzwm || true

uninstall:
	rm -f $(BINDIR)/zzwm $(BINDIR)/zzwm-run $(BINDIR)/zzwm-bar $(BINDIR)/zzwm-help $(BINDIR)/startZZWM.sh
	rm -f $(XSESSIONSDIR)/zzwm.desktop