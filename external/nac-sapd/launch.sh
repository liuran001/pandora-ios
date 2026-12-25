#!/bin/sh
# Default remains the existing Go Mescal sapd. The unified NAC daemon replaces it only by explicit opt-in,
# with both its executable and verified AOSKit payload present, so 127.0.0.1:8099 has exactly one owner.
if /hakios/bin/jbsetup boot-arg apple_nac_local=1 && \
   [ -x /hakios/bin/hakios-nac-sapd ] && [ -f /hakios/share/nac-sapd/AOSKit_x86_64.zlib ]; then
	exec /hakios/bin/jbsetup job /hakios/LaunchDaemons/com.ioshyper.nac-sapd.plist
fi
exec /usr/local/sapd
