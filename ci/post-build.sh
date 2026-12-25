#!/bin/bash
# Checks the finished kernel against its real compile records. Runs in the UniXNU checkout.
set -euo pipefail
python3 - <<'PY_CAPTURE'
from pathlib import Path
import hashlib,json,shutil
root=Path('out/zeta/tree');out=Path('out/zeta/logs/native27-build-inputs');out.mkdir()
files=list((root/'build/boot-progress').glob('*'))
obj=root/'build/xnu-12377.121.6/ios-obj/DEVELOPMENT_ARM64_BCM2837'
files += list(obj.glob('bsd/DEVELOPMENT/ubc_subr.o*'))
files += list(obj.glob('bsd/DEVELOPMENT/vfs_subr.o*'))
files += list(obj.glob('bsd/DEVELOPMENT/mach_loader.o*'))
files += [obj/'bsd/DEVELOPMENT/kern_exec.o.json',obj/'osfmk/DEVELOPMENT/startup.o.json',obj/'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json']
files += list((root/'build/storage-12377').glob('*.json'))
files += list((root/'build/storage-12377').glob('*.log'))
files += list((root/'build/storage-12377').glob('NativeIos27*.o'))
files += list((root/'build/storage-12377/ios27-profile').glob('*'))
manifest={}
for path in files:
 if not path.is_file():continue
 rel=path.relative_to(root);target=out/rel;target.parent.mkdir(parents=True,exist_ok=True);shutil.copyfile(path,target)
 manifest[str(rel)]={'sha256':hashlib.sha256(path.read_bytes()).hexdigest(),'bytes':path.stat().st_size}
(out/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
PY_CAPTURE
python3 "$DEVICE_DIR/scripts/check-zeta-ios27-native-objects.py" --tree "$PWD/out/zeta/tree" --profile-header "$PWD/out/zeta/tree/build/storage-12377/ios27-profile/NativeIos27StorageProfile.h" --provider-manifest "$DEVICE_DIR/package/NativeIos27ProviderPins.json" --output "$PWD/out/zeta/logs/native27-storage-object-check"
python3 - <<'PY_INDEXED'
from pathlib import Path
import hashlib,json,subprocess
root=Path('out/zeta/tree');obj=root/'build/xnu-12377.121.6/ios-obj/DEVELOPMENT_ARM64_BCM2837'
record=obj/'bsd/DEVELOPMENT/ubc_subr.o.json'
r=json.loads(record.read_text().strip().rstrip(','))
args=r['arguments']
defines=[args[i+1] for i,v in enumerate(args[:-1]) if v=='-D']+[v[2:] for v in args if v.startswith('-D') and len(v)>2]
assert [v for v in defines if v.startswith('XNU_IOS27_TEXT_FIXUPS')]==['XNU_IOS27_TEXT_FIXUPS=1']
assert '-mkernel' in args and '-mios-version-min=26.0' in args
source=Path(r['file']);native=obj/'bsd/DEVELOPMENT/ubc_subr.o'
raw=obj/'mach.development.bcm2837.unstripped.noctf'
required=['_cs_ios27_text_fixup_parsed','_cs_ios27_text_fixup_applied','_cs_ios27_text_fixup_rejected','_cs_ios27_text_fixup_mismatched_pages','_cs_ios27_text_fixup_page_lookups','_cs_text_fixup_restore_range','_cs_text_fixup_restored_ranges']
proof={}
for kind,path in [('object',native),('linked_kernel',raw)]:
 nm=subprocess.check_output(['xcrun','nm',str(path)],text=True)
 for symbol in required:assert any(line.split()[-1:]==[symbol] for line in nm.splitlines()),(kind,symbol)
 proof[kind]={'sha256':hashlib.sha256(path.read_bytes()).hexdigest(),'bytes':path.stat().st_size,'required_symbols_present':required}
output=Path('out/zeta/logs/native27-indexed-sdk-check');output.mkdir()
(output/'ubc_subr.c').write_bytes(source.read_bytes())
(output/'ubc_subr.o.json').write_bytes(record.read_bytes())
(output/'ubc_subr.o').write_bytes(native.read_bytes())
proof.update(result='pass',profile_enabled=True,source_sha256=hashlib.sha256(source.read_bytes()).hexdigest(),compile_record_sha256=hashlib.sha256(record.read_bytes()).hexdigest(),native_vm_execution=False)
(output/'result.json').write_text(json.dumps(proof,indent=2)+'\n')
PY_INDEXED
python3 - <<'PY_FSTAB'
from pathlib import Path
import hashlib,json,shutil,subprocess
root=Path('out/zeta/tree');obj=root/'build/xnu-12377.121.6/ios-obj/DEVELOPMENT_ARM64_BCM2837'
record=obj/'bsd/DEVELOPMENT/vfs_subr.o.json'
r=json.loads(record.read_text().strip().rstrip(','));args=r['arguments']
defines=[args[i+1] for i,v in enumerate(args[:-1]) if v=='-D']+[v[2:] for v in args if v.startswith('-D') and len(v)>2]
assert [v for v in defines if v.startswith('XNU_EDT_FSTAB')]==['XNU_EDT_FSTAB=1']
assert '-mkernel' in args and '-mios-version-min=26.0' in args
source=Path(r['file']);text=source.read_text()
assert 'edt_fstab_mounted_data' in text and 'mp != vnode_mount(rootvnode)' in text and 'EDT_ROLE_DATA   64' in text
output=Path('out/zeta/logs/native27-fstab-sdk-check');output.mkdir()
proof={}
for kind,path in [('source',source),('compile_record',record),('object',obj/'bsd/DEVELOPMENT/vfs_subr.o'),('linked_kernel',obj/'mach.development.bcm2837.unstripped.noctf')]:
 proof[kind]={'sha256':hashlib.sha256(path.read_bytes()).hexdigest(),'bytes':path.stat().st_size}
 if kind in ('source','compile_record','object'):shutil.copyfile(path,output/path.name)
 if kind in ('object','linked_kernel'):
  nm=subprocess.check_output(['xcrun','nm',str(path)],text=True)
  assert any(line.split()[-1:]==['_sysctl_edt_fstab'] for line in nm.splitlines())
proof.update(result='pass',profile_enabled=True,native_mount_execution=False)
(output/'result.json').write_text(json.dumps(proof,indent=2)+'\n')
PY_FSTAB
python3 - <<'PY_LOADER'
from pathlib import Path
import hashlib,json,shutil,subprocess
root=Path('out/zeta/tree');obj=root/'build/xnu-12377.121.6/ios-obj/DEVELOPMENT_ARM64_BCM2837'
record=obj/'bsd/DEVELOPMENT/mach_loader.o.json';r=json.loads(record.read_text().strip().rstrip(','))
args=r['arguments'];assert '-mkernel' in args and '-mios-version-min=26.0' in args
source=Path(r['file']);text=source.read_text()
assert text.index('addr = kalloc_data(alloc_size, Z_WAITOK);') < text.index('cs_text_fixup_restore_range(vp, (memory_object_offset_t)file_offset, addr, alloc_size);') < text.index('valid = cs_validate_range(vp,')
output=Path('out/zeta/logs/native27-loader-sdk-check');output.mkdir();proof={}
for kind,path in [('source',source),('compile_record',record),('object',obj/'bsd/DEVELOPMENT/mach_loader.o'),('linked_kernel',obj/'mach.development.bcm2837.unstripped.noctf')]:
 proof[kind]={'sha256':hashlib.sha256(path.read_bytes()).hexdigest(),'bytes':path.stat().st_size}
 if kind in ('source','compile_record','object'):shutil.copyfile(path,output/path.name)
 if kind=='object':
  nm=subprocess.check_output(['xcrun','nm',str(path)],text=True)
  assert any(line.split()[-2:]==['U','_cs_text_fixup_restore_range'] for line in nm.splitlines())
proof.update(result='pass',private_loader_buffer_hook=True,ordinary_signature_checks_preserved=True,native_repeat_exec=False)
(output/'result.json').write_text(json.dumps(proof,indent=2)+'\n')
PY_LOADER

python3 - <<'PY_LOCKDOWN'
from pathlib import Path
import hashlib,json,shutil,subprocess
root=Path('out/zeta/tree');obj=root/'build/xnu-12377.121.6/ios-obj/DEVELOPMENT_ARM64_BCM2837'
record=obj/'bsd/DEVELOPMENT/lockdown_mode.o.json';r=json.loads(record.read_text().strip().rstrip(','));source=Path(r['file']);text=source.read_text()
assert 'uint64_t state = (uint64_t)get_lockdown_mode_state();' in text
assert 'CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN' in text
assert 'return SYSCTL_OUT(req, &state, sizeof(state));' in text
assert 'SYSCTL_INT(_security_mac, OID_AUTO, lockdown_mode_state,' in text
out=Path('out/zeta/logs/native27-lockdown-sdk-check');out.mkdir();proof={}
for kind,path in [('source',source),('compile_record',record),('object',obj/'bsd/DEVELOPMENT/lockdown_mode.o'),('linked_kernel',obj/'mach.development.bcm2837.unstripped.noctf')]:
 proof[kind]={'sha256':hashlib.sha256(path.read_bytes()).hexdigest(),'bytes':path.stat().st_size}
 if kind!='linked_kernel':shutil.copyfile(path,out/path.name)
 if kind in ('object','linked_kernel'):
  nm=subprocess.check_output(['xcrun','nm',str(path)],text=True)
  assert any(line.split()[-1:]==['_sysctl_lockdown_mode_state_public'] for line in nm.splitlines())
proof.update(result='pass',public_output_bytes=8,real_kernel_state=True,read_only=True,native_execution=False)
(out/'result.json').write_text(json.dumps(proof,indent=2)+'\n')
PY_LOCKDOWN

python3 - <<'PY_OWNER'
from pathlib import Path
import hashlib,json,shutil,subprocess
root=Path('out/zeta/tree');obj=root/'build/xnu-12377.121.6/ios-obj/DEVELOPMENT_ARM64_BCM2837'
record=obj/'bsd/DEVELOPMENT/kern_exec.o.json';r=json.loads(record.read_text().strip().rstrip(','));source=Path(r['file']);text=source.read_text();args=r['arguments']
defines=[args[i+1] for i,v in enumerate(args[:-1]) if v=='-D']+[v[2:] for v in args if v.startswith('-D') and len(v)>2]
assert 'XNU_IOS27_CRYPTEXES=1' in defines and 'XNU_OWNER_DATA_MOUNT=1' in defines
assert '-mkernel' in args and '-mios-version-min=26.0' in args
assert 'ios27-owner-runtime' in text and 'isolated_watchdog' in text
out=Path('out/zeta/logs/native27-owner-runtime-sdk-check');out.mkdir();proof={}
for kind,path in [('source',source),('compile_record',record),('object',obj/'bsd/DEVELOPMENT/kern_exec.o')]:
 proof[kind]={'sha256':hashlib.sha256(path.read_bytes()).hexdigest(),'bytes':path.stat().st_size};shutil.copyfile(path,out/path.name)
subprocess.run(['python3','scripts/check-ios27-owner-runtime.py','--source',str(source.parents[2]),'--output',str(out/'host')],check=True)
proof.update(result='pass',real_sdk_compilation=True,explicit_opt_in=True,native_execution=False)
(out/'result.json').write_text(json.dumps(proof,indent=2)+'\n')
PY_OWNER

python3 - <<'PY_SPAWN'
from pathlib import Path
import json,subprocess
obj=Path('out/zeta/tree/build/xnu-12377.121.6/ios-obj/DEVELOPMENT_ARM64_BCM2837')
r=json.loads((obj/'bsd/DEVELOPMENT/kern_exec.o.json').read_text().strip().rstrip(','));source=Path(r['file']);text=source.read_text()
assert 'native_ios27_spawnattr_copyin(px_args.attrp, px_args.attr_size, is_64, &px_sa)' in text
assert 'wire + 0xbc' in text and 'wire + 0xc0' in text and 'wire + 0xb8' in text
subprocess.run(['python3','scripts/check-ios27-spawnattr.py','--source',str(source.parents[2]),'--output','out/zeta/logs/native27-spawnattr-sdk-host'],check=True)
PY_SPAWN

python3 - <<'PY_GPU_STAGE'
from pathlib import Path
import hashlib,json,shutil,subprocess
root=Path('out/zeta/tree');obj=root/'build/xnu-12377.121.6/ios-obj/DEVELOPMENT_ARM64_BCM2837';display=root/'build/native-legacy-display';out=Path('out/zeta/logs/native27-gpu-staging-sdk-check');out.mkdir()
record=obj/'bsd/DEVELOPMENT/vfs_syscalls.o.json';r=json.loads(record.read_text().strip().rstrip(','));source=Path(r['file']);assert 'native_owner_mkdir_gpu_path' in source.read_text()
shell_record=json.loads((display/'ZetaShell.command.json').read_text());shell_source=Path(shell_record['source']);assert 'native_owner_mkdir_gpu_path(argv[1])' in shell_source.read_text()
proof={}
for kind,path in [('vfs_source',source),('vfs_record',record),('vfs_object',obj/'bsd/DEVELOPMENT/vfs_syscalls.o'),('shell_source',shell_source),('shell_record',display/'ZetaShell.command.json'),('shell_object',display/'ZetaShell.o'),('display_object',display/'NativeLegacyDisplay.o'),('display_source',root/'kits/zeta/NativeLegacyDisplay.cpp'),('display_record',display/'NativeLegacyDisplay.command.json'),('presenter_object',display/'NativeGOPPresenter.o'),('presenter_record',display/'NativeGOPPresenter.command.json'),('display_build_report',display/'build-report.json')]:
 assert path.is_file(),path
 proof[kind]={'sha256':hashlib.sha256(path.read_bytes()).hexdigest(),'bytes':path.stat().st_size};shutil.copyfile(path,out/path.name)
for path in [obj/'bsd/DEVELOPMENT/vfs_syscalls.o',obj/'mach.development.bcm2837.unstripped.noctf']:
 nm=subprocess.check_output(['xcrun','nm',str(path)],text=True);assert any(line.split()[-1:]==['_native_owner_mkdir_gpu_path'] for line in nm.splitlines())
subprocess.run(['python3','scripts/check-owner-gpu-mkdir.py','--source',str(source.parents[2]),'--output',str(out/'host')],check=True)
proof.update(result='pass',real_sdk_compilation=True,native_directory_creation=False,native_graphics=False)
(out/'result.json').write_text(json.dumps(proof,indent=2)+'\n')
PY_GPU_STAGE
