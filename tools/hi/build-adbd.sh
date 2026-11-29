#!/bin/bash
# build-adbd.sh SRC OUT: an adb daemon for the Hi (ARMv7, static, musl) with zig as the cross-compiler.
#
# SRC is the "core" directory of android-tools 4.2.2 as nocry's rescue build has it (buildroot's
# package with nocry's patch: no Android, shell is /bin/sh, listens on TCP as well as USB).
# The firmware's own adbd will not do: its "adb shell" is a login prompt, and it runs away with
# the processor when there is no USB device port to serve.  Listens on TCP port 5555.
set -e
SRC=${1:?the android-tools core directory}; OUT=${2:?the file to write}
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
cp -r "$SRC" "$W/core"; cd "$W"
sed -i 's/local_init(5554)/local_init(5555)/' core/adbd/adb.c
# nocry's rescue listens on the machine itself only (a relay opens it); here: on the network
sed -i 's/socket_loopback_server(port, SOCK_STREAM)/socket_inaddr_any_server(port, SOCK_STREAM)/' core/adbd/transport_local.c
grep -q 'socket_inaddr_any_server(port, SOCK_STREAM)' core/adbd/transport_local.c
# started before the loopback interface is up it cannot listen on 127.0.0.1:5037 (which only
# programs on the printer itself would use) and gave up: four starts in a boot's log
python3 - <<'PY'
import re
p='core/adbd/adb.c'; s=open(p).read()
a="""        if(install_listener(local_name, "*smartsocket*", NULL, 0)) {
            exit(1);
        }"""
assert a in s
open(p,'w').write(s.replace(a,"""        install_listener(local_name, "*smartsocket*", NULL, 0);"""))
PY
# musl has no sys/cdefs.h
mkdir -p inc/sys; cat > inc/sys/cdefs.h <<'H'
#ifdef __cplusplus
#define __BEGIN_DECLS extern "C" {
#define __END_DECLS }
#else
#define __BEGIN_DECLS
#define __END_DECLS
#endif
H
# authentication is off (see adb.c: auth_enabled stays 0 without Android's properties), so
# the one function of Android's libmincrypt it would call is never reached
echo 'int RSA_verify(void *k, const void *s, int n, const void *h) { return 0; }' > rsa_stub.c
F="rsa_stub.c"
for f in adb backup_service fdevent transport transport_local transport_usb adb_auth_client sockets \
         services file_sync_service jdwp_service framebuffer_service remount_service \
         usb_linux_client log_service utils base64; do F="$F core/adbd/$f.c"; done
for f in abort_socket socket_inaddr_any_server socket_local_client socket_local_server \
         socket_loopback_client socket_loopback_server socket_network_client list load_file \
         android_reboot; do F="$F core/libcutils/$f.c"; done
zig cc -target arm-linux-musleabihf -mcpu=cortex_a7 -static -O2 -w \
    -DADB_HOST=0 -DHAVE_FORKEXEC=1 -D_XOPEN_SOURCE -D_GNU_SOURCE -DALLOW_ADBD_ROOT=1 \
    -DHAVE_SYMLINKS -DBOARD_ALWAYS_INSECURE -DHAVE_TERMIO_H -DADBD_NON_ANDROID \
    -Iinc -Icore/adbd -Icore/include $F -o "$OUT"
ls -la "$OUT"
