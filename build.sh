#!/usr/bin/env bash
set -euo pipefail
KBUILD_BUILD_USER="samw662" 
export KBUILD_BUILD_HOST="fuckingkerneldust"
export PYTHONDONTWRITEBYTECODE=1
export GIT_OPTIONAL_LOCKS=0

# 1. Paths and build parameters
usage() { printf 'Usage: %s [--skip-con] [--incremental] (--vbmeta-16|--vbmeta-17) | [--skip-con] --package-last [--vbmeta-16|--vbmeta-17]\n' "$0" >&2; exit 2; }
mode=clean ANDROID_VERSION= skip_con=0
for option in "$@"; do
  case "$option" in
    --skip-con) skip_con=1 ;;
    --vbmeta-16|--vbmeta-17) [[ -z "$ANDROID_VERSION" ]] || usage; ANDROID_VERSION=${option##*-} ;;
    --incremental|--package-last) [[ "$mode" == clean ]] || usage; mode=${option#--} ;;
    *) usage ;;
  esac
done
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
FINAL=$ROOT/out/ctwo
published_android() {
  python3 - "$FINAL" "$skip_con" <<'PY'
import json, sys
from pathlib import Path
out = Path(sys.argv[1])
path = out / 'ctwo-build-provenance.json'
if sys.argv[2] == '1' and (out / 'ctwo-android-version').is_file():
    print((out / 'ctwo-android-version').read_text().strip())
    raise SystemExit(0)
if not path.is_file():
    raise SystemExit('No matching published CTWO build to package')
print(json.loads(path.read_text()).get('android_version', '17'))
PY
}
if [[ "$mode" == package-last && -z "$ANDROID_VERSION" ]]; then
  ANDROID_VERSION=$(published_android)
fi
[[ "$ANDROID_VERSION" == 16 || "$ANDROID_VERSION" == 17 ]] || usage
CONFIG=$ROOT/scripts/config.json
readarray -t firmware_paths < <(python3 - "$CONFIG" "$ANDROID_VERSION" <<'PY'
import json, sys
data = json.load(open(sys.argv[1]))
entry = data['firmware_inputs'].get('android' + sys.argv[2])
if entry:
    print(data['kernel_root'])
    print(entry['firmware_directory'])
    print(entry['vbmeta']['path'])
    print(entry['vbmeta']['sha256'])
    print(data['toolchain_path'])
PY
)
[[ ${#firmware_paths[@]} == 5 ]] || { echo "Complete Android $ANDROID_VERSION firmware inputs are unavailable" >&2; exit 1; }
KERNEL=${firmware_paths[0]}
FIRMWARE=${firmware_paths[1]}
VBMETA_STOCK=${firmware_paths[2]}
VBMETA_SHA=${firmware_paths[3]}
CLANG=${firmware_paths[4]}
[[ -f "$KERNEL/Makefile" && -f "$KERNEL/scripts/kconfig/merge_config.sh" ]] || { echo 'External kernel source is unavailable' >&2; exit 1; }
KERNEL=$(cd "$KERNEL" && pwd -P)
[[ "$KERNEL" == "$ROOT" ]] || { echo 'Configured source differs from the build wrapper checkout' >&2; exit 1; }
RAM=/tmp/ctwo-sm8635-$UID
[[ "$RAM" == /* && "$RAM" != / ]] || { echo 'Invalid RAM build directory' >&2; exit 1; }
case "$RAM/" in "$KERNEL/"*) echo 'RAM build directory is inside the source tree' >&2; exit 1;; esac
SRC=$RAM/src
BUILD=$RAM/out
RELEASES=$HOME/Documents/ctwo/kernel/build/dlkm-releases
if [[ ! -d "$FIRMWARE" || ! -f "$VBMETA_STOCK" ]] ||
   { (( ! skip_con )) && [[ $(sha256sum "$VBMETA_STOCK" | cut -d' ' -f1) != "$VBMETA_SHA" ]]; }; then
  echo "Selected Android $ANDROID_VERSION firmware inputs are missing or changed" >&2
  exit 1
fi
USE_CCACHE=1
CCACHE_DIR=$HOME/.cache/ccache
[[ "$CLANG" == /* ]] || CLANG=$HOME/$CLANG
START=$SECONDS
PENDING= BACKUP= GIT_TMP= PACKAGE_TMP=
mkdir -p "$KERNEL/out/logs"
exec 7>"$KERNEL/out/.ctwo-build.lock"
flock -n 7 || { echo 'Another CTWO build or package operation is active' >&2; exit 1; }
LOG=$(mktemp "$KERNEL/out/logs/ctwo-$(date +%Y%m%d-%H%M%S).XXXXXXXX.log")
exec > >(tee -a "$LOG") 2>&1
finish() {
  result=$?
  trap - EXIT
  if (( result != 0 )); then
    [[ -z "$BACKUP" || -e "$FINAL" ]] || mv -T "$BACKUP" "$FINAL"
    [[ -z "$PENDING" ]] || rm -rf -- "$PENDING"
    [[ -z "$PACKAGE_TMP" ]] || rm -rf -- "$PACKAGE_TMP"
  fi
  [[ -z "$GIT_TMP" ]] || rm -rf -- "$GIT_TMP"
  printf 'Exit: %d  Time: %dm %ds  Log: %s\n' "$result" "$(((SECONDS-START)/60))" "$(((SECONDS-START)%60))" "$LOG"
  exit "$result"
}
trap finish EXIT

job_limit() {
  python3 - "$ROOT/scripts" "$(nproc)" "$1" <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
from validate import job_limit
print(job_limit(int(sys.argv[2]), int(sys.argv[3])))
PY
}

if [[ "$mode" != package-last ]]; then
# 2. Toolchain and compiler environment
if (( ! skip_con )); then
python3 - "$ROOT/scripts" <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
from package import overlay_tool_sources
overlay_tool_sources()
PY
fi
if [[ -n "${MAKEFLAGS-}${MFLAGS-}${GNUMAKEFLAGS-}${MAKEFILES-}" ]]; then
  echo 'Clear inherited make flags and makefiles before building' >&2
  exit 1
fi
for setting in KBUILD_SRC KBUILD_OUTPUT KBUILD_EXTMOD KBUILD_KCONFIG KBUILD_MIXED_TREE \
  KBUILD_MODPOST_WARN KBUILD_MODPOST_NOFINAL KBUILD_EXTRA_SYMBOLS \
  KCONFIG_CONFIG KCONFIG_AUTOCONFIG KCONFIG_AUTOHEADER KCONFIG_TRISTATE KCONFIG_SPLITCONFIG \
  GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_COMMON_DIR GIT_OBJECT_DIRECTORY; do
  if [[ -v "$setting" ]]; then
    printf 'Unset %s before building\n' "$setting" >&2
    exit 1
  fi
done
for tool in clang ld.lld llvm-ar llvm-nm llvm-objcopy llvm-strip; do
  [[ -x "$CLANG/$tool" ]] || { echo "Missing tool: $CLANG/$tool" >&2; exit 1; }
done
for tool in rsync findmnt flock python3 pkg-config; do
  command -v "$tool" >/dev/null || { echo "Missing tool: $tool" >&2; exit 1; }
done
if [[ $(pkg-config --modversion libcrypto 2>/dev/null || true) == 4.* && -f /usr/lib/openssl-3/pkgconfig/libcrypto.pc ]]; then
  export PKG_CONFIG_PATH="/usr/lib/openssl-3/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
fi
crypto=$(pkg-config --modversion libcrypto)
[[ "$crypto" != 4.* ]] || { echo 'OpenSSL 3 development files are required for extract-cert' >&2; exit 1; }
export PATH="$CLANG:$PATH" CCACHE_BASEDIR="$SRC"
# Match the external-module Makefile; CONFIG_LOCALVERSION supplies the suffix.
MAKE=(make -C "$SRC" "O=$BUILD" ARCH=arm64 "LLVM=$CLANG/" LLVM_IAS=1 LOCALVERSION=)
if [[ "$USE_CCACHE" == 1 ]]; then
  command -v ccache >/dev/null || { echo 'Missing tool: ccache' >&2; exit 1; }
  export CCACHE_DIR CCACHE_COMPILERCHECK=content
  mkdir -p "$CCACHE_DIR"
  MAKE+=("CC=ccache $CLANG/clang")
fi

disk_free=$(df -B1 --output=avail "$KERNEL/out" | tail -n 1)
(( disk_free >= 2 * 1024 * 1024 * 1024 )) || { echo 'Not enough space in out/: at least 2 GiB is needed for selected artifacts' >&2; exit 1; }

# 3. Prepare RAM storage; tmpfs quotas can be smaller than df free space.
mkdir -p "$RAM"
[[ ! -L "$RAM" ]] || { echo 'RAM build directory must not be a symlink' >&2; exit 1; }
mount=$(findmnt -T "$RAM" -n -o TARGET)
[[ $(findmnt -T "$RAM" -n -o FSTYPE) == tmpfs ]] || { echo "RAM build directory is not tmpfs: $RAM" >&2; exit 1; }
[[ "$RAM" != "$mount" ]] || { echo 'Use a dedicated directory beneath the tmpfs mount' >&2; exit 1; }
exec 9>"$RAM/.ctwo.lock"
flock -n 9 || { echo 'Another CTWO build is using this RAM directory' >&2; exit 1; }
[[ ! -L "$SRC" && ! -L "$BUILD" ]] || { echo 'RAM source or output is a symlink' >&2; exit 1; }
state_args=(--source "$KERNEL" --staged "$SRC" --out "$BUILD" --clang "$CLANG" --android-version "$ANDROID_VERSION")
paths=$RAM/ctwo-source-paths.list
fast_state=$RAM/ctwo-fast-state
ksu_head=$(git -C "$KERNEL/KernelSU" rev-parse --verify 'HEAD^{commit}')
if (( skip_con )); then
  python3 - "$ROOT/scripts" "$KERNEL" "$paths" <<'PY'
import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
from validate import stage_paths
stage_paths(Path(sys.argv[2]), Path(sys.argv[3]))
PY
  tool_identity=$(stat -Lc '%n %i %s %y' "$CLANG"/{clang,ld.lld,llvm-ar,llvm-nm,llvm-objcopy,llvm-strip})
  fast_key=$(printf '%s\n' "$ANDROID_VERSION" "$ksu_head" "$tool_identity" \
    "$(sha256sum "$ROOT/build.sh" "$ROOT/scripts/validate.py")")
  if [[ "$mode" == incremental ]] &&
     { [[ ! -f "$fast_state" || $(cat "$fast_state") != "$fast_key" || ! -s "$BUILD/.config" ]] ||
       ! cmp -s "$paths" "$RAM/ctwo-fast-paths.list"; }; then
    printf '%s\n' 'No compatible fast incremental baseline. Starting with clean Kbuild output.'
    mode=clean
  fi
  rm -f -- "$RAM/ctwo-incremental.json"
else
  python3 "$ROOT/scripts/validate.py" build-state "$mode" "${state_args[@]}" --final "$FINAL"
fi
rm -f -- "$fast_state"
if [[ "$mode" == clean ]]; then
  rm -rf -- "$SRC" "$BUILD"
fi
mkdir -p "$SRC" "$BUILD"

# 4. Mirror source without writing to the repository's worktree or Git state.
mirror=(rsync -a --no-times --from0 --files-from="$paths" "$KERNEL/" "$SRC/")
if (( skip_con )); then
  if [[ "$mode" == incremental ]]; then
    "${mirror[@]}" --checksum --itemize-changes > "$RAM/ctwo-source-changes"
    # Reuse output only for content edits of ordinary compilation inputs.
    if awk '
      substr($0, 2, 1) == "d" { next }
      $0 !~ /^>f[cs.+]{2}[.T][.]{6} / || $0 ~ /^.{11} (scripts|KernelSU)\// ||
        $0 !~ /\.(c|h|S|s|dts|dtsi)$/ { changed = 1 }
      END { exit !changed }
    ' "$RAM/ctwo-source-changes"; then
      printf '%s\n' 'Build structure or configuration changed. Resetting Kbuild output.'
      rm -rf -- "$BUILD"
      mkdir -p "$BUILD"
      mode=clean
    fi
  else
    "${mirror[@]}"
  fi
else
"${mirror[@]}" --checksum
python3 - "$KERNEL" "$SRC" "$RAM/source-snapshot.json" "$ROOT/scripts" "$RAM/ctwo-build-plan.json" <<'PY'
import json, sys
from pathlib import Path
kernel, staged, target, tools, plan = map(Path, sys.argv[1:])
sys.path.insert(0, str(tools))
from validate import source_snapshot
record = source_snapshot(kernel, staged)
expected = json.loads(plan.read_text())
if record != expected['build']['source']:
    raise SystemExit('Staged source differs from source checkout')
if any((staged / name).stat().st_mtime_ns <= expected['previous_completed_ns']
       for name in expected['changed']):
    raise SystemExit('Staged source timestamps do not invalidate previous build outputs')
target.write_text(json.dumps(record) + '\n')
PY
fi
rm -f -- "$BUILD/ctwo-build-provenance.json"
if (( ! skip_con )); then
cmp -s "$ROOT/scripts/ctwo-external-modules.mk" "$SRC/scripts/ctwo-external-modules.mk" || { echo 'Staged external-module Makefile differs' >&2; exit 1; }
python3 - "$ROOT/scripts" "$BUILD/ctwo-pipeline-inputs.json" <<'PY'
import json, sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
from validate import pipeline_snapshot
Path(sys.argv[2]).write_text(json.dumps(pipeline_snapshot(Path(sys.argv[1]).parent), indent=2) + '\n')
PY
fi
# Give a retained build credit for space already reserved by its outputs.
required=$((12 * 1024 * 1024 * 1024))
if [[ "$mode" == incremental ]]; then
  used=$(du -s -B1 -- "$BUILD" | cut -f1)
  required=$(( required - used > 0 ? required - used : 0 ))
fi
available=$(df -B1 --output=avail "$RAM" | tail -n 1)
(( available >= required )) || { echo "Not enough tmpfs space: $available bytes free, $required required" >&2; exit 1; }
if [[ ,$(findmnt -T "$RAM" -n -o OPTIONS), == *,usrquota,* ]]; then
  quota_left=$(python3 - "$mount" <<'PY'
import ctypes, os, sys
class Quota(ctypes.Structure):
    _fields_ = [(name, ctypes.c_uint64) for name in
                ('hard', 'soft', 'used', 'ihard', 'isoft', 'iused', 'btime', 'itime')]
    _fields_ += [('valid', ctypes.c_uint32)]
quota = Quota()
fd = os.open(sys.argv[1], os.O_RDONLY | os.O_DIRECTORY)
try:
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.syscall(443, fd, 0x80000700, os.getuid(), ctypes.byref(quota)):
        raise OSError(ctypes.get_errno(), 'quotactl_fd failed')
finally:
    os.close(fd)
limits = [value for value in (quota.hard, quota.soft) if value]
print(min(limits) * 1024 - quota.used if limits else 2**63 - 1)
PY
  )
  (( quota_left >= required )) || { echo "Not enough user tmpfs quota: $quota_left bytes free, $required required" >&2; exit 1; }
fi
JOBS=$(job_limit "$required")
printf 'Kbuild workers: %s\n' "$JOBS"
# The submodule gitfile points into the excluded parent .git directory.
if (( ! skip_con )); then
[[ "$ksu_head" == "$(git -C "$KERNEL" rev-parse --verify HEAD:KernelSU)" ]] || { echo 'KernelSU differs from the recorded submodule commit' >&2; exit 1; }
fi
GIT_TMP=$(mktemp -d "$RAM/.ctwo-ksu-git.XXXXXXXX")
git clone --quiet --shared --no-checkout -- "$KERNEL/KernelSU" "$GIT_TMP/checkout"
git -C "$GIT_TMP/checkout" update-ref --no-deref HEAD "$ksu_head"
rm -rf -- "$SRC/KernelSU/.git"
mv -- "$GIT_TMP/checkout/.git" "$SRC/KernelSU/.git"
git -C "$SRC/KernelSU" read-tree HEAD
# Populate the scratch index's stat cache. KernelSU's Kbuild uses diff-index,
# which otherwise treats a fresh read-tree index as dirty despite matching files.
git -C "$SRC/KernelSU" update-index -q --refresh
if (( ! skip_con )); then
[[ "$(git -C "$SRC/KernelSU" describe --abbrev=0 --tags)" == "$(git -C "$KERNEL/KernelSU" describe --abbrev=0 --tags)" &&
   "$(git -C "$SRC/KernelSU" rev-list --count HEAD)" == "$(git -C "$KERNEL/KernelSU" rev-list --count HEAD)" ]] || { echo 'Staged KernelSU version metadata differs' >&2; exit 1; }
if git -C "$KERNEL/KernelSU" diff --quiet HEAD --; then source_dirty=0; else source_dirty=1; fi
if git -C "$SRC/KernelSU" diff-index --quiet HEAD --; then staged_dirty=0; else staged_dirty=1; fi
[[ "$source_dirty" == "$staged_dirty" ]] || { echo 'Staged KernelSU dirty state differs' >&2; exit 1; }
fi
rm -rf -- "$GIT_TMP"
GIT_TMP=

# 5. Resolve the existing defconfig and ordered device fragments.
# merge_config.sh creates temporary files in its working directory.
if [[ "$mode" == clean ]]; then
(cd "$BUILD" && KCONFIG_CONFIG="$BUILD/.config" "$SRC/scripts/kconfig/merge_config.sh" -m \
  "$SRC/arch/arm64/configs/gki_defconfig" \
  "$SRC/arch/arm64/configs/vendor/pineapple_GKI.config" \
  "$SRC/arch/arm64/configs/vendor/ctwo.config")
"${MAKE[@]}" -j"$JOBS" olddefconfig
fi

# 6. Build Image, in-tree modules, DTBs/DTBOs and dependency-ordered external modules.
compile_start=$SECONDS
"${MAKE[@]}" -j"$JOBS" Image dtbs modules
# Kbuild 6.1 passes the extra symbol files to modpost but omits them as prerequisites.
cat > "$RAM/ctwo-modpost-dependencies.mk" <<'MAKEFILE'
ifneq ($(strip $(M)),)
ifneq ($(strip $(KBUILD_EXTRA_SYMBOLS)),)
$(M)/Module.symvers: $(KBUILD_EXTRA_SYMBOLS)
endif
endif
MAKEFILE
MAKEFILES="$RAM/ctwo-modpost-dependencies.mk" \
  make -C "$BUILD" -f "$SRC/scripts/ctwo-external-modules.mk" -j"$JOBS" \
  "KERNEL_OUT=$BUILD" "LLVM=$CLANG/" "CC=ccache $CLANG/clang" "CTWO_SKIP_CON=$skip_con" WLAN_PROFILE=kiwi_v2 \
  securemsm mmrm hw-fence sync-fence ext-display synx dsp graphics rmnet-mem rmnet-sch \
  b2-bm-adsp-ulog b2-goodix-fod b2-mmi-annotate b2-mmi-info b2-mmi-relay b2-mmi-sys-temp \
  b2-moto-usbnet b2-moto-reboot b2-moto-sched b2-sensors-class b2-st54spi b2-stmvl53l3 b2-wl2868c b2-ubwcp \
  b2-camera b2-display b2-dataipa b3-bluetooth b3-video b3-eva b3-rmnet-core b3-rmnet-aps \
  b3-rmnet-offload b3-rmnet-perf b3-rmnet-perf-tether b3-rmnet-shs b3-rmnet-wlan \
  b3-mmi-charger b3-qti-charger b3-adaptive-charge b3-lpd-mitigate b3-con-dfpar b3-mmap-fault b3-utags \
  b5-audio b5-touchscreen b5-goodix b5-st21nfc b5-sx937x b5-qm35 nxp-nci wlan
printf 'Kbuild elapsed: %ss\n' "$((SECONDS-compile_start))"

# 7. Publish the selected artifacts from the completed Kbuild output.
metadata=()
if (( ! skip_con )); then
for file in arch/arm64/boot/Image System.map Module.symvers modules.order \
  include/config/kernel.release .config certs/signing_key.pem certs/signing_key.x509 \
  include/generated/gki_module_unprotected.h include/generated/gki_module_protected_exports.h \
  vendor/qcom/opensource/wlan/qcacld-3.0/core/hdd/src/.wlan_hdd_main.o.cmd; do
  [[ -s "$BUILD/$file" ]] || { echo "Missing artifact: $file" >&2; exit 1; }
done
for tree in cliffs-ctwo-base.dtb cliffs-ctwo-dvt1-overlay.dtbo \
  cliffs-ctwo-dvt1b-overlay.dtbo cliffs-ctwo-evb3-overlay.dtbo; do
  [[ -s "$BUILD/arch/arm64/boot/dts/vendor/qcom/$tree" ]] || { echo "Missing device tree: $tree" >&2; exit 1; }
done
cmp -s "$ROOT/scripts/ctwo-external-modules.mk" "$SRC/scripts/ctwo-external-modules.mk" || { echo 'External-module Makefile changed during compilation' >&2; exit 1; }
python3 "$ROOT/scripts/validate.py" provenance --source "$KERNEL" --out "$BUILD" --build-log "$LOG" --snapshot "$RAM/source-snapshot.json" --pipeline-inputs "$BUILD/ctwo-pipeline-inputs.json" --android-version "$ANDROID_VERSION" --clang "$CLANG"
metadata=(ctwo-build-provenance.json ctwo-pipeline-inputs.json)
fi
# Keep paths relative to the build root for packaging.
(cd "$BUILD" && {
  printf '%s\0' arch/arm64/boot/Image vmlinux System.map .config \
    include/config/kernel.release include/generated/utsrelease.h \
    include/generated/gki_module_unprotected.h include/generated/gki_module_protected_exports.h \
    certs/signing_key.pem certs/signing_key.x509 scripts/sign-file \
    modules.builtin modules.builtin.modinfo "${metadata[@]}" \
    vendor/qcom/opensource/wlan/qcacld-3.0/core/hdd/src/.wlan_hdd_main.o.cmd
  find . -type f \( -name '*.ko' -o -name '*.dtb' -o -name '*.dtbo' \
    -o -name Module.symvers -o -name modules.order \) -printf '%P\0'
} | sort -zu > ctwo-artifacts.list)
artifact_bytes=$(cd "$BUILD" && xargs -0 -a ctwo-artifacts.list stat -c %s -- | \
  awk '{size += $1} END {printf "%.0f\n", size}')
disk_free=$(df -B1 --output=avail "$KERNEL/out" | tail -n 1)
(( disk_free >= artifact_bytes + 256 * 1024 * 1024 )) || { echo 'Not enough space in out/ for the selected artifacts' >&2; exit 1; }
PENDING=$(mktemp -d "$KERNEL/out/.ctwo.pending.XXXXXXXX")
chmod 700 "$PENDING"
if (( ! skip_con )); then
  (cd "$BUILD" && xargs -0 -a ctwo-artifacts.list sha256sum > "$PENDING/ctwo-artifacts.sha256")
fi
rsync -a --from0 --files-from="$BUILD/ctwo-artifacts.list" "$BUILD/" "$PENDING/"
if (( skip_con )); then
  printf '%s\n' "$ANDROID_VERSION" > "$PENDING/ctwo-android-version"
else
(cd "$PENDING" && sha256sum --quiet -c ctwo-artifacts.sha256)
cp "$ROOT/scripts/config.json" "$PENDING/ctwo-config-at-build.json"
cp "$ROOT/build.sh" "$PENDING/ctwo-build-wrapper-at-build.sh"
python3 "$ROOT/scripts/validate.py" build-state finish "${state_args[@]}" --final "$PENDING"
fi
if [[ -e "$FINAL" ]]; then
  [[ ! -L "$FINAL" ]] || { echo 'Refusing symlink output' >&2; exit 1; }
  BACKUP=$(mktemp -d "$KERNEL/out/.ctwo.previous.XXXXXXXX")
  rmdir "$BACKUP"
  mv -T "$FINAL" "$BACKUP"
fi
mv -T "$PENDING" "$FINAL"
PENDING=
[[ -z "$BACKUP" ]] || rm -rf -- "$BACKUP"
BACKUP=
if (( skip_con )); then
  cp "$paths" "$RAM/ctwo-fast-paths.list"
  printf '%s\n' "$fast_key" > "$fast_state"
else
  mv -T "$RAM/ctwo-incremental.ready" "$RAM/ctwo-incremental.json"
fi
printf 'Artifacts: %s\nKernel: %s\n' "$FINAL" "$(cat "$FINAL/include/config/kernel.release")"
fi

# 8. Package the matching build with the existing CTWO partition tools.
package_flags=()
if (( skip_con )); then
  [[ -d "$FINAL" && ! -L "$FINAL" ]] || { echo 'No usable CTWO build output' >&2; exit 1; }
  version_at_build=$(published_android)
  [[ "$version_at_build" == "$ANDROID_VERSION" ]] || { echo 'Requested firmware version differs from the completed build' >&2; exit 1; }
  package_flags=(--skip-con --jobs "$(job_limit 0)")
else
  python3 "$ROOT/scripts/validate.py" recover --out "$FINAL" --android-version "$ANDROID_VERSION"
fi
mkdir -p "$RELEASES"
exec 8>"$RELEASES/.ctwo-package.lock"
flock 8
highest=0
for path in "$RELEASES"/LOS-OSS-TEST*; do
  [[ -d "$path" && ! -L "$path" ]] || continue
  name=${path##*/}
  if [[ "$name" =~ ^LOS-OSS-TEST([0-9]+)$ ]]; then
    number=$((10#${BASH_REMATCH[1]}))
    (( number > highest )) && highest=$number
  fi
done
release=$RELEASES/LOS-OSS-TEST$((highest + 1))
[[ ! -e "$release" && ! -L "$release" ]] || { echo "Release already exists: $release" >&2; exit 1; }
PACKAGE_TMP=$(mktemp -d "$RELEASES/.LOS-OSS-TEST$((highest + 1)).XXXXXXXX")
package_start=$SECONDS
python3 "$ROOT/scripts/package.py" boot --out "$FINAL" --firmware "$FIRMWARE" --release "$PACKAGE_TMP" --android-version "$ANDROID_VERSION" "${package_flags[@]}"
python3 "$ROOT/scripts/package.py" dlkm --out "$FINAL" --firmware "$FIRMWARE" --release "$PACKAGE_TMP" --android-version "$ANDROID_VERSION" "${package_flags[@]}"
if (( skip_con )); then
  python3 "$ROOT/scripts/package.py" dev-vbmeta --stock "$VBMETA_STOCK" --output "$PACKAGE_TMP/vbmeta.img" --skip-con
else
  python3 "$ROOT/scripts/package.py" dev-vbmeta --stock "$VBMETA_STOCK" --output "$PACKAGE_TMP/vbmeta.img"
  python3 "$ROOT/scripts/validate.py" gate --out "$FINAL" --firmware "$FIRMWARE" --release "$PACKAGE_TMP" --vbmeta-stock "$VBMETA_STOCK" --android-version "$ANDROID_VERSION"
fi
for image in boot.img vendor_boot.img dtbo.img vendor_dlkm.img system_dlkm.img vbmeta.img; do
  [[ -s "$PACKAGE_TMP/$image" ]] || { echo "Missing image: $image" >&2; exit 1; }
done
mv --no-clobber -T "$PACKAGE_TMP" "$release"
[[ ! -e "$PACKAGE_TMP" && -d "$release" ]] || { echo 'Release publication failed' >&2; exit 1; }
PACKAGE_TMP=
printf 'Packaging elapsed: %ss\n' "$((SECONDS-package_start))"
printf 'Release: %s\n' "$release"
