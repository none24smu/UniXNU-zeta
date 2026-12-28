#!/bin/bash
# The programs a Mac would bring, built from pinned public sources into inputs/linux. Finished parts are not built again.
set -euo pipefail
. "$(dirname "$0")/env.sh"; T=$ZETA_TOOLS; H=$T/host; J=$(nproc); mkdir -p "$T"/{src,bin,logs,include/mach-o,done} "$H"; cd "$T/src"
missing=; for tool in clang clang++ lld llvm-strip cmake make autoreconf bison flex m4 csh unifdef curl git rsync xz dsymutil glslangValidator spirv-val ninja; do command -v $tool >/dev/null || missing="$missing $tool"; done
[ -z "$missing" ] || { echo "missing programs:$missing (README.md lists the packages)" >&2; exit 1; }
fetch() {  # fetch NAME URL COMMIT
  [ -d "$1/.git" ] || { git init -q "$1"; git -C "$1" remote add origin "$2"; }
  [ "$(git -C "$1" rev-parse HEAD 2>/dev/null)" = "$3" ] || { git -C "$1" fetch -q --depth 1 origin "$3"; git -C "$1" checkout -q --force "$3"; }
}
part() {  # part NAME: run build_NAME once
  [ -f "$T/done/$1" ] && return; echo "building $1"
  (set -e; "build_$1") > "$T/logs/$1.log" 2>&1 || { echo "$1 failed, see $T/logs/$1.log" >&2; exit 1; }
  touch "$T/done/$1"
}
build_blocks() {
  fetch blocksruntime https://github.com/mackyle/blocksruntime.git 9cc93ae2b58676c23fd02cf0c686fa15b7a3ff81
  cd blocksruntime; ./buildlib; mkdir -p "$H"/{lib,include}; cp libBlocksRuntime.a "$H/lib/"; cp BlocksRuntime/Block*.h "$H/include/"
}
build_dispatch() {
  fetch libdispatch https://github.com/tpoechtrager/apple-libdispatch.git 75d416fbffb9ef05e94559d193917ffb007c6f0d
  cmake -S libdispatch -B libdispatch/b -DCMAKE_C_COMPILER=/usr/bin/clang -DCMAKE_CXX_COMPILER=/usr/bin/clang++ -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$H"
  make -C libdispatch/b -j"$J" install
}
build_cctools() {  # Apple's linker and object file tools
  fetch cctools https://github.com/tpoechtrager/cctools-port.git 7c795a0577400813459beed403ac1399197cd9a5
  cd cctools/cctools; ./configure --prefix="$H" --target=arm64-apple-darwin --with-libdispatch="$H" --with-libblocksruntime="$H" CC=/usr/bin/clang CXX=/usr/bin/clang++
  make -j"$J"; make install; for name in loader nlist fat reloc; do cp include/mach-o/$name.h "$T/include/mach-o/"; done
}
build_mig() {
  fetch bootstrap_cmds https://github.com/markmentovai/bootstrap_cmds.git f337e600741638896fb6056ce87c6479f74b89a3
  cd bootstrap_cmds; autoreconf --install; sh configure --prefix="$H"; make -j"$J"; make install
}
build_awk() {  # the awk of macOS; the kernel's scripts rely on it
  fetch awk https://github.com/onetrueawk/awk.git 72e9b56caddb4a6f8d1405315a5183c26b8650a4; make -C awk CC="gcc" ; cp awk/a.out "$H/bin/awk"
}
build_make() {
  curl -sfL https://ftp.gnu.org/gnu/make/make-4.4.1.tar.gz -o make.tar.gz
  echo 'dd16fb1d67bfab79a72f5e8390735c49e3e8e70b4945a15ab1f81ddb78658fb3  make.tar.gz' | sha256sum -c; tar xzf make.tar.gz; rm make.tar.gz
  cd make-4.4.1; ./configure --prefix="$H"; make -j"$J"; cp make "$H/bin/make"
}
build_swift() {  # clang 21 with arm64e, from swift.org; only the compiler is kept (650 MB of 3 GB)
  mkdir -p "$T/swift"
  curl -sfL https://download.swift.org/swift-6.3.2-release/ubuntu2404/swift-6.3.2-RELEASE/swift-6.3.2-RELEASE-ubuntu24.04.tar.gz | tar -xz -C "$T/swift" \
    --strip-components=1 --wildcards '*/usr/bin/clang*' '*/usr/bin/llvm*' '*/usr/lib/clang/*'
  "$T/swift/usr/bin/clang" --version | grep -F 4e6cdf5caf79efbe1fab78387437ad6372c4b8df
}
build_rust() {
  export CARGO_HOME=$T/cargo RUSTUP_HOME=$T/rustup; curl -sfL https://static.rust-lang.org/rustup/dist/x86_64-unknown-linux-gnu/rustup-init -o rustup-init; chmod +x rustup-init
  ./rustup-init -y --no-modify-path --profile minimal --default-toolchain 1.98.0 --target aarch64-apple-ios
}
export PATH=/usr/bin:/bin:$H/bin     # the parts are programs for this computer, so not through the wrappers
# The compiler is the largest download, so it comes in beside the rest.
part swift & swift=$!; part rust & rust=$!
part blocks; part dispatch; part cctools; part mig; part awk; part make; wait $swift; wait $rust
cd "$T/bin"
for name in nm otool strip lipo libtool nmedit ctf_insert codesign_allocate install_name_tool ar ranlib as; do ln -sfn ../host/bin/arm64-apple-darwin-$name $name; done
for name in ld ld64; do ln -sfn ../host/bin/arm64-apple-darwin-ld $name; done
for name in mig migcom awk make; do ln -sfn ../host/bin/$name $name; done
for name in llvm-ar llvm-nm llvm-objcopy llvm-objdump; do ln -sfn ../swift/usr/bin/$name $name; done
ln -sfn "$(PATH=/usr/bin:/bin command -v m4)" gm4
ln -sfn "$(command -v lld)" ld64.lld      # for programs; the compiler package's own refuses iOS
mkdir -p ../llvm; for name in ar ranlib strip nm; do ln -sfn "$(command -v llvm-$name)" ../llvm/$name; done      # first in line for programs
echo "the tools are ready in $T"
