#!/bin/bash
# Narrow root helper for unattended iOS-root fixes: creates directories inside
# build/iosroot-next.img and nothing else. Start it once, loaded into memory
# so later edits of this file cannot change the running copy:
#
#   sudo bash -c "$(cat tools/ocean-root-helper.sh)" ocean-root-helper "$PWD"
#
# Request: write build/helper/request (as the normal user), lines
#   mkdir UID PATH        PATH relative to the image root, under private/var/
# The helper fscks the image, mounts it, creates each missing component of
# each PATH (owner UID:UID, mode 0755; never through a symlink), unmounts,
# fscks twice and writes build/helper/result. Stop it with Ctrl-C.
set -uo pipefail
repo=${1:?repo path}
cd "$repo" || exit 1
user=$(stat -c %U .)
img=build/iosroot-next.img
dir=build/helper
mkdir -p "$dir"; chown "$user:" "$dir"
echo "== ocean root helper: waiting for $dir/request (Ctrl-C to stop)"

handle() {
	local m line op uid path rel cur part ok=1
	[[ -f $img && ! -L $img ]] || { echo "no $img"; return 1; }
	fsck.hfsplus -f -y "$img" | tail -1
	m=$(mktemp -d)
	mount -t hfsplus -o loop,force,nodev,nosuid,noexec "$img" "$m" || { rmdir "$m"; return 1; }
	while read -r op uid path; do
		[[ -z $op || $op == \#* ]] && continue
		if [[ $op != mkdir || ! $uid =~ ^[0-9]{1,3}$ || ! $path =~ ^private/var/[A-Za-z0-9._/-]+$ || $path == *..* ]]; then
			echo "refused: $op $uid $path"; ok=0; continue
		fi
		cur=$m
		IFS=/ read -ra parts <<<"$path"
		for part in "${parts[@]}"; do
			[[ -z $part ]] && continue
			cur=$cur/$part
			if [[ -L $cur ]]; then echo "refused (symlink): ${cur#$m/}"; ok=0; break; fi
			if [[ ! -e $cur ]]; then
				mkdir "$cur" && chown "$uid:$uid" "$cur" && chmod 0755 "$cur" && echo "mkdir $uid ${cur#$m/}"
			elif [[ ! -d $cur ]]; then echo "refused (not a dir): ${cur#$m/}"; ok=0; break; fi
		done
	done < "$dir/request.work"
	sync; umount "$m"; rmdir "$m"
	fsck.hfsplus -f -y "$img" | tail -1
	fsck.hfsplus -f -y "$img" | tail -1
	[[ $ok == 1 ]]
}

while :; do
	if [[ -f $dir/request && ! -L $dir/request ]]; then
		mv "$dir/request" "$dir/request.work"
		echo "== request $(date +%T)"
		{ handle; echo "rc=$?"; } 2>&1 | tee "$dir/result.tmp"
		chown "$user:" "$dir/result.tmp"; mv "$dir/result.tmp" "$dir/result"
		rm -f "$dir/request.work"
	fi
	sleep 5
done
