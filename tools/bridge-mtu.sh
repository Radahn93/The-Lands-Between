#!/bin/sh
# Large packets (MTU 65518) on the Thunderbolt Bridge after every start of macOS.
#
#   sudo sh bridge-mtu.sh install      now and at every start
#   sudo sh bridge-mtu.sh uninstall    no longer; the present value stays until the next start
#   sh bridge-mtu.sh status
#
# Installs one file, /Library/LaunchDaemons/org.tbx.bridge-mtu.plist. It runs once per start, waits up to two
# minutes for bridge0, sets its members first (the bridge takes no other value than theirs) and then the bridge.
# The value survives re-plugging and sleep. Only traffic over the Thunderbolt Bridge is affected.

LABEL=org.tbx.bridge-mtu
PLIST=${PLIST:-/Library/LaunchDaemons/$LABEL.plist}

write_plist() {
	cat > "$1" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Label</key>
	<string>org.tbx.bridge-mtu</string>
	<key>RunAtLoad</key>
	<true/>
	<key>ProgramArguments</key>
	<array>
		<string>/bin/sh</string>
		<string>-c</string>
		<string>n=0
while [ $n -lt 60 ]; do
	m=$(ifconfig bridge0 2>/dev/null | awk '$1 == "member:" {print $2}')
	if [ -n "$m" ]; then
		ok=1
		for i in $m; do ifconfig "$i" mtu 65518 || ok=0; done
		[ $ok = 1 ] &amp;&amp; ifconfig bridge0 mtu 65518 &amp;&amp; exit 0
	fi
	n=$((n + 1))
	sleep 2
done
exit 1</string>
	</array>
	<key>EnvironmentVariables</key>
	<dict>
		<key>PATH</key>
		<string>/usr/bin:/bin:/usr/sbin:/sbin</string>
	</dict>
</dict>
</plist>
EOF
}

need_root() { [ "$(id -u)" = 0 ] || { echo "run it with sudo"; exit 1; }; }

status() {
	[ -f "$PLIST" ] && echo "installed: $PLIST" || echo "not installed"
	for i in $(ifconfig bridge0 2>/dev/null | awk '$1 == "member:" {print $2}') bridge0; do
		echo "$i: $(ifconfig "$i" 2>/dev/null | grep -o 'mtu [0-9]*')"
	done
}

case "$1" in
install)
	need_root
	launchctl bootout "system/$LABEL" 2>/dev/null
	write_plist "$PLIST" && chown root:wheel "$PLIST" && chmod 644 "$PLIST" && plutil -lint -s "$PLIST" || exit 1
	launchctl bootstrap system "$PLIST" || exit 1
	sleep 3
	status
	;;
uninstall)
	need_root
	launchctl bootout "system/$LABEL" 2>/dev/null
	rm -f "$PLIST"
	status
	;;
status) status ;;
print) write_plist /dev/stdout ;;
*) sed -n '2,11p' "$0" ;;
esac
