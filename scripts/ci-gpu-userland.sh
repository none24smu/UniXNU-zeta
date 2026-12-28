#!/bin/bash
# Build the Adreno Metal userland for the Duo 2, on macOS or (through linux/userland.sh) on Linux: Turnip (Mesa freedreno Vulkan with the Darwin kernel backend),
# the metal2vulkan bridge and the NativeAdrenoMetal plugin bundle, from UniXNU's own scripts (docs/drivers/native-adreno.md, Build).
#
#   ci-gpu-userland.sh UNIXNU_CHECKOUT ZETA_CHECKOUT OUTPUT_DIR
#
# The board's submodule patches (package/<module>-*.patch, in name order) are applied to the checkout's submodules, which on the
# runner are throwaway copies. The Mesa and metal2vulkan sources are fetched at the commits UniXNU pins and patched with its recorded
# series; nothing proprietary is used: no firmware, no Apple binaries beyond the SDK. The simulated checks (check-*) need macOS.
set -euo pipefail
U=$(cd "$1" && pwd)
Z=$(cd "$2" && pwd)
OUT=$3
mkdir -p "$OUT"
MAC=; [ "$(uname)" != Darwin ] || MAC=1

for module in NativeAdreno NativeMetal NativeMobileDisplay; do
  for patch in "$Z"/package/"$module"-*.patch; do
    [ -f "$patch" ] || continue
    # Kernel side only: the plugin on the phone was built without it.
    case "$patch" in */NativeAdreno-zzzzzz-cache-batch.patch|*/NativeAdreno-zzzzzzz-times.patch) continue;; esac
    patch -p1 --forward -d "$U/drivers/$module" -i "$patch"
  done
done
for patch in "$Z"/package/ArmSmmu4K-*.patch; do
  [ -f "$patch" ] || continue
  patch -p1 --forward -d "$U/kits/ArmSmmu4K" -i "$patch"
done

[ -z "$MAC" ] || brew install glslang shaderc spirv-tools vulkan-headers llvm bison flex ninja >/dev/null
# UniXNU names the translator's patches one by one; this board adds its own.
python3 - "$U/scripts/build-native-metal-bridge.py" <<'PYSERIES'
import pathlib,sys
p=pathlib.Path(sys.argv[1]);t=p.read_text();a="'0017-smaller-pool-blocks.patch'"
assert t.count(a)==1
p.write_text(t.replace(a,a+", '0018-program-scope-bindings.patch', '0019-turn-surfaces-in-place.patch', '0020-adreno-660-facts.patch'"))
PYSERIES
[ -z "$MAC" ] || export PATH="$(brew --prefix llvm)/bin:$PATH"

# Mesa's build tools: meson, mako and friends in .cache/mesa-venv; bison 3.8 and flex in .cache/mesa-tools/bin
# (build-turnip-darwin.py puts both first on PATH).
python3 -m venv "$U/.cache/mesa-venv"
"$U/.cache/mesa-venv/bin/pip" install -q meson mako pyyaml packaging ply
mkdir -p "$U/.cache/mesa-tools/bin"
for tool in bison flex; do ln -sf "$(if [ -n "$MAC" ]; then echo "$(brew --prefix $tool)/bin/$tool"; else command -v $tool; fi)" "$U/.cache/mesa-tools/bin/$tool"; done

pin() {  # pin JSON KEY.PATH
  python3 -c 'import json,sys; d=json.load(open(sys.argv[1]))
for k in sys.argv[2].split("."): d=d[k]
print(d if not isinstance(d,list) else "\n".join(d))' "$1" "$2"
}
fetch() {  # fetch DIR REPOSITORY COMMIT
  if [ ! -d "$1/.git" ]; then
    git init -q "$1"
    git -C "$1" remote add origin "$2"
  fi
  git -C "$1" fetch -q --depth 1 origin "$3"
  git -C "$1" checkout -q --force "$3"
  # This is an ephemeral, pinned CI source checkout. Recorded patches add new
  # untracked files, which checkout --force alone leaves behind on cache reuse.
  git -C "$1" clean -fd
}

MESA_PINS=$U/scripts/data/adreno-compiler-inputs.json
# This board's Mesa patches go after UniXNU's.
cp "$Z"/patches/mesa/*.patch "$U/patches/mesa/"
python3 - "$MESA_PINS" "$Z"/patches/mesa/*.patch <<'PYMESAPINS'
import json,pathlib,sys
p=pathlib.Path(sys.argv[1]);d=json.loads(p.read_text())
d['patches']+=[n for n in ('patches/mesa/'+pathlib.Path(a).name for a in sys.argv[2:]) if n not in d['patches']]
p.write_text(json.dumps(d,indent=2)+'\n')
PYMESAPINS
# Reuse only a completely verified patched source tree. Keeping source mtimes
# lets Ninja reuse compiled Mesa rather than rebuilding it on every CI retry.
if [ "$(git -C "$U/.cache/mesa-work" rev-parse HEAD 2>/dev/null || true)" = "$(pin "$MESA_PINS" mesa.commit)" ] &&
 python3 - "$U" "$MESA_PINS" > "$OUT/mesa-cache-verification.log" 2>&1 <<'PYMESA'
import json,pathlib,sys
root=pathlib.Path(sys.argv[1]);sys.path.insert(0,str(root/'scripts'))
from mesa_patch_identity import validate_recorded_patches
validate_recorded_patches(root,root/'.cache/mesa-work',json.load(open(sys.argv[2])))
PYMESA
then
  echo 'Reusing verified Mesa source and compiler work'
else
  fetch "$U/.cache/mesa-work" "$(pin "$MESA_PINS" mesa.mirror)" "$(pin "$MESA_PINS" mesa.commit)"
  pin "$MESA_PINS" patches | while read -r patch; do
    git -C "$U/.cache/mesa-work" apply "$U/$patch"
  done
fi
M2V_PINS=$U/scripts/data/gpu-metal-vulkan-inputs.json
M2V_DIR=$U/.cache/gpu-reference/metal2vulkan
M2V_COMMIT=$(pin "$M2V_PINS" translator.commit)
# Preserve source mtimes only for this exact pin and recorded runtime series.
# Older cached trees contain the previous series; reset that ephemeral checkout
# before the bridge verifies the new overlapping patch chain.
M2V_SERIES=$(python3 - "$U/drivers/NativeMetal/bridge/patches" <<'PYHASH'
import hashlib,pathlib,sys
h=hashlib.sha256()
for p in sorted(pathlib.Path(sys.argv[1]).glob('*.patch')):
 h.update(p.name.encode()+b'\0'+p.read_bytes())
print(h.hexdigest())
PYHASH
)
M2V_MARKER=$M2V_DIR/.git/zeta-runtime-series
if [ "$(git -C "$M2V_DIR" rev-parse HEAD 2>/dev/null || true)" != "$M2V_COMMIT" ] ||
   [ "$(cat "$M2V_MARKER" 2>/dev/null || true)" != "$M2V_SERIES" ]; then
  fetch "$M2V_DIR" "$(pin "$M2V_PINS" translator.repository)" "$M2V_COMMIT"
fi
printf '%s\n' "$M2V_SERIES" > "$M2V_MARKER"

cd "$U"
if [ -n "$MAC" ]; then
HOST_RUST_TARGET=$(python3 -c 'import platform; print({"arm64":"aarch64-apple-darwin","x86_64":"x86_64-apple-darwin"}[platform.machine()])')
rustup toolchain install 1.98.0 --profile minimal --target aarch64-apple-ios --target "$HOST_RUST_TARGET"

python3 scripts/check-turnip-submit-backpressure.py --output build/zeta-submit-pressure
python3 scripts/build-turnip-darwin.py --target host
python3 scripts/build-turnip-darwin.py --target ios
# The priming-cache control links this library, so build it before running the
# complete peer suite rather than relying on a previous local invocation.
python3 scripts/build-native-metal-bridge.py --target host
# Every available host check must pass. The missing device-specific Apple UI
# recipes are the only explicit skips; a cache or transport failure is fatal.
python3 scripts/check-turnip-darwin-host.py --skip-unavailable-ui-recipes
python3 "$Z/scripts/check-zeta-heap-aliasing.py" "$U"
python3 "$Z/scripts/check-zeta-display-cache.py" "$U"
python3 "$Z/scripts/check-zeta-surface-planes.py" "$U"
python3 "$Z/scripts/check-zeta-blit-subresources.py" "$U"
python3 "$Z/scripts/check-zeta-msaa-resolve.py" "$U"
python3 scripts/build-adreno-metal-plugin.py
else
  python3 scripts/build-turnip-darwin.py --target ios
  # The recording of Turnip's first job is made by the simulation; the plugin does without it.
  sed -i "/gen-turnip-replay.py'/d" scripts/build-adreno-metal-plugin.py
  python3 scripts/build-adreno-metal-plugin.py
fi

cp -R build/adreno-metal-plugin/. "$OUT/"
if [ -n "$MAC" ]; then
cp build/zeta-heap-aliasing/host.log "$OUT/heap-aliasing-host.log"
cp build/zeta-heap-aliasing/negative-control.log "$OUT/heap-aliasing-negative-control.log"
cp build/zeta-display-cache/*.log "$OUT/"
cp build/zeta-surface-planes/host.log "$OUT/surface-planes-host.log"
cp build/zeta-blit-subresources/host.log "$OUT/blit-subresources-host.log"
cp build/zeta-blit-subresources/negative-control.log "$OUT/blit-subresources-negative-control.log"
cp build/zeta-msaa-resolve/host.log "$OUT/msaa-resolve-host.log"
cp build/zeta-msaa-resolve/negative-control.log "$OUT/msaa-resolve-negative-control.log"
cp build/zeta-submit-pressure/fixed.log "$OUT/submit-pressure-host.log"
cp build/zeta-submit-pressure/old.log "$OUT/submit-pressure-negative-control.log"
fi
# Carry the board's verified discovery policy with every later GPU build. Image
# preparation consumes this snapshot rather than silently inheriting an old seed.
python3 - "$Z/package/graphics-userland-profile.json" "$OUT" "$Z" "$U" <<'PYPROFILE'
import json,pathlib,sys,subprocess,os
source=pathlib.Path(sys.argv[1]);out=pathlib.Path(sys.argv[2])
profile=json.loads(source.read_text());clients=profile['metal_clients']
assert clients and len(clients)==len(set(clients)) and '*' not in clients
assert all(name and not any(c.isspace() for c in name) for name in clients)
(out/'graphics-userland-profile.json').write_text(json.dumps(profile,indent=2)+'\n')
(out/'NativeAdrenoMetal.clients').write_text(''.join(name+'\n' for name in clients))
revision=lambda path:subprocess.check_output(['git','-C',path,'rev-parse','HEAD'],text=True).strip()
(out/'build-run.json').write_text(json.dumps({
    'run':os.environ.get('GITHUB_RUN_ID'), 'device_source':revision(sys.argv[3]),
    'unixnu_source':revision(sys.argv[4]), 'result':'build-and-host-controls-passed' if sys.platform=='darwin' else 'built'
},indent=2)+'\n')
PYPROFILE
(cd "$OUT" && find . -type f | sort > files.txt)
