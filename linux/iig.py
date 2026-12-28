#!/usr/bin/env python3
"""iig.py --def X.iig --header X.h --impl X.iig.cpp: stands in for Apple's closed iig tool when the kernel is built on Linux.

The header iig generates for each interface is in the macOS SDK (Kernel.framework/Headers/DriverKit). The code it generates carries
calls between the kernel and driver extensions, which this phone has none of: iig-calls.txt lists what the kernel refers to."""
import os, re, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SDK = Path(os.environ['ZETA_SDK_MACOS'])/'System/Library/Frameworks/Kernel.framework/Headers/DriverKit'
CLASSES = [('IOEventLink', 'OSObject'), ('IOWorkGroup', 'OSObject'), ('IODispatchQueue', 'OSObject'), ('OSAction', 'OSObject'),
           ('IODataQueueDispatchSource', 'IODispatchSource'), ('IOInterruptDispatchSource', 'IODispatchSource'),
           ('IOServiceNotificationDispatchSource', 'IODispatchSource'), ('IOServiceStateNotificationDispatchSource', 'IODispatchSource')]


def implementation(name):
    """The C++ symbol of METHOD_Impl(arguments) for the symbol of METHOD(arguments, supermethod)."""
    at, parts = 3, []
    while name[at].isdigit():
        digits = re.match(r'\d+', name[at:])[0]; start = at+len(digits); at = start+int(digits); parts.append(name[start:at])
    arguments = re.sub(r'PFiP15OSMetaClassBase\w*IORPCE$', '', name[at+1:]) or 'v'
    parts[-1] += '_Impl'
    return '_ZN'+''.join(f'{len(p)}{p}' for p in parts)+'E'+arguments


def code():
    out = ['#include <IOKit/IOLib.h>', '#include <IOKit/IOService.h>', '#include <IOKit/IOUserClient.h>', '#include <IOKit/IOUserServer.h>',
           '#include <DriverKit/IODispatchSource.h>']
    out += [f'#include <DriverKit/{name}.h>' for name, _ in CLASSES]
    out += ['OSDefineMetaClassAndAbstractStructors(IODispatchSource, OSObject);']
    out += [f'OSDefineMetaClassAndStructors({name}, {base});' for name, base in CLASSES]
    out += ['extern "C" {']; count = 0
    for line in (HERE/'iig-calls.txt').read_text().splitlines():
        if line.startswith('#') or not line: continue
        kind, name = line.split()
        if kind == 'call': out.append(f'__asm__(".text\\n.globl _{name}\\n.p2align 2\\n_{name}:\\n\\tb _{implementation(name)}\\n");')
        else:
            out.append(f'IOReturn iigNone{count}(void) __asm__("_{name}");\nIOReturn iigNone{count}(void) {{return kIOReturnUnsupported;}}'); count += 1
    # The compiler's coverage runtime, which only Apple's compiler links into a kernel.
    out += ['uint64_t __llvm_profile_get_size_for_buffer_internal(void) {return 0;}', 'int __llvm_profile_write_buffer_internal(void) {return -1;}', '}']
    return '\n'.join(out)+'\n'


def header(name):
    path = SDK/f'{name}.h'
    if not path.exists(): sys.exit(f'iig: the macOS SDK has no {name}.h')
    text = path.read_text()
    if name == 'IOUserServer' and 'IOUserServer_Panic_Args' not in text:
        # XNU 12377.121 has one method more than the SDK of macOS 26.1.
        def put(old, new):
            nonlocal text
            if old not in text: sys.exit(f'iig: unexpected {name}.h in this macOS SDK')
            text = text.replace(old, new+old, 1)
        put('#include <DriverKit/OSObject.h>', ''.join(f'#define kIOUserServrMax{n}Length 1024\n' for n in ('PanicReason', 'ExitReason', 'ModulePath')))
        put('#define IOUserServer_Exit_Args', '#define IOUserServer_Panic_Args \\\n        const char * reason\n\n')
        put('    kern_return_t\\\n    Exit(\\\n', '    kern_return_t\\\n    Panic(\\\n        const char * reason,\\\n        OSDispatchMethod supermethod = NULL);\\\n\\\n')
        put('    kern_return_t\\\n    Exit_Impl(', '    kern_return_t\\\n    Panic_Impl(IOUserServer_Panic_Args);\\\n\\\n')
    return text


words = sys.argv[1:]; words = words[:words.index('--')] if '--' in words else words
option = lambda key: words[words.index(key)+1] if key in words else None
name = Path(option('--def')).stem
if option('--header'): Path(option('--header')).write_text(header(name))
if option('--impl'): Path(option('--impl')).write_text(code() if name == 'OSObject' else f'/* {name} */\n')
