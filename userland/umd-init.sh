#!/var/jb/bin/sh
# launchd's boot task "usermanagerd" (usermanagerd --init), which it skips when it boots from a RAM disk or the flash as
# HakiOS does: the user session and the personas (/private/var/keybags/persona.kb). Without them there is no personal
# persona, and Files' "On My iPhone" stays disabled (fileproviderd: "Persona List failed"; 12-04). Once: a data volume
# that has persona.kb is left alone. The key bags as they were are copied aside first; without that copy it does not run.
K=/private/var/keybags
[ -f "$K/persona.kb" ] && exit 0
B=/private/var/keybags.before-umd-init
if [ ! -d "$B" ]; then
	/var/jb/bin/cp -Rp "$K" "$B" || { echo "umd-init: the key bags could not be copied aside: not run"; exit 1; }
fi
/usr/libexec/usermanagerd --init
echo "umd-init: usermanagerd --init: $? (key bags as they were in $B)"
