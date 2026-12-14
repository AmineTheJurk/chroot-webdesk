#!/data/data/com.termux/files/usr/bin/bash
# Run in Termux as the normal user (not root):  bash start-webdesk.sh
# Prepares everything and opens a shell inside the chroot. It does NOT start the desktop.
# Chroot somewhere else?  R=/path/to/chroot bash start-webdesk.sh

R="${R:-/data/local/ubuntu}"
T="${PREFIX:-/data/data/com.termux/files/usr}/tmp"
HERE="$(cd "$(dirname "$0")" && pwd)"

[ "$(id -u)" != 0 ] || { echo "Run this as the normal Termux user, not root."; exit 1; }

pkg install -y x11-repo && pkg install -y virglrenderer-android tsu || exit 1

pkill -f virgl_test_server
virgl_test_server_android >/dev/null 2>&1 &
sleep 2

# Runs as root. Single-quoted: only use double quotes inside.
ROOT_PART='
unset LD_PRELOAD
[ -x "$R/usr/bin/apt-get" ] || { echo "No Ubuntu chroot at $R (set R=...)"; exit 1; }
m() { mountpoint -q "$2" || mount $1 "$2" || { echo "mount failed: $2"; exit 1; }; }
m "-o bind /dev" "$R/dev"
m "-o bind /dev/pts" "$R/dev/pts"
m "-t proc proc" "$R/proc"
m "-t sysfs sysfs" "$R/sys"
mkdir -p "$R/dev/shm"
m "-t tmpfs -o size=512M,mode=1777 tmpfs" "$R/dev/shm"
m "-o bind $T" "$R/tmp"

# Copy the compiled program into the chroot (copy only, nothing is run).
BIN="$R/usr/local/bin/chroot-webdesk"
if [ -f "$HERE/chroot-webdesk" ] && ! cmp -s "$HERE/chroot-webdesk" "$BIN"; then
  mkdir -p "$R/usr/local/bin"
  cp "$HERE/chroot-webdesk" "$BIN.new" && chmod 755 "$BIN.new" && mv "$BIN.new" "$BIN" || exit 1
fi

exec chroot "$R" /usr/bin/env -i HOME=/root TERM="${TERM:-xterm}" PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin /bin/bash -l
'
exec su -mm -c "R='$R'; T='$T'; HERE='$HERE'; $ROOT_PART"
