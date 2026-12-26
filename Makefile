# Requires libtirpc (headers and library), rpcgen, and rpcsvc/rstat.x.
# On Debian and Ubuntu: apt install libtirpc-dev rpcsvc-proto

CC = cc
CFLAGS = -O2 -Wall
TIRPC_CFLAGS = -I/usr/include/tirpc
TIRPC_LIBS = -ltirpc
RSTAT_X = /usr/include/rpcsvc/rstat.x

all: idler

idler: idler.c rstat_xdr.c
	$(CC) $(CFLAGS) -DSVR4 $(TIRPC_CFLAGS) $(LDFLAGS) -o $@ idler.c rstat_xdr.c $(TIRPC_LIBS) -lm

# XDR routines formerly provided by librpcsvc
rstat_xdr.c: $(RSTAT_X)
	rm -f $@
	rpcgen -c -o $@ $(RSTAT_X)

clean:
	rm -f idler idler.o rstat_xdr.c

install: idler
	install -d $(DESTDIR)/usr/bin $(DESTDIR)/usr/share/man/man1
	install idler $(DESTDIR)/usr/bin/idler
	install idler.1 $(DESTDIR)/usr/share/man/man1/idler.1

.PHONY: all clean install
