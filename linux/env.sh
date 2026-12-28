# Source this: the tools and SDKs the Linux builds use.
ZETA_LINUX=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd); ZETA_INPUTS=${ZETA_INPUTS:-$(dirname "$ZETA_LINUX")/inputs}
ZETA_TOOLS=$ZETA_INPUTS/linux; ZETA_SDK_IOS=$ZETA_INPUTS/sdk/iPhoneOS.sdk; ZETA_SDK_MACOS=$ZETA_INPUTS/sdk/MacOSX.sdk
export ZETA_LINUX ZETA_INPUTS ZETA_TOOLS ZETA_SDK_IOS ZETA_SDK_MACOS PATH="$ZETA_LINUX/bin:$ZETA_TOOLS/bin:$PATH"
export HOST_CC=hostcc HOST_FLEX=flex HOST_BISON=bison HOST_GM4=m4 HOST_CODESIGN=codesign
# ZETA_USERLAND=1: for programs that run inside iOS, not for the kernel.
if [ -n "${ZETA_USERLAND:-}" ]; then export PATH="$ZETA_LINUX/bin:$ZETA_TOOLS/llvm:$ZETA_TOOLS/cargo/bin:$PATH" CARGO_HOME=$ZETA_TOOLS/cargo RUSTUP_HOME=$ZETA_TOOLS/rustup; fi
