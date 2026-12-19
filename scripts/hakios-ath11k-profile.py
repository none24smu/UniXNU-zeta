#!/usr/bin/env python3
"""Make a separate, pinned ath11k source copy for the QCA6490 major-1 port of the mars tree.

The original Linux 7.0.14 source remains untouched. Register/RX definitions are
the audited WCN6855 definitions; CE2 gets the original QCA6490 3200-byte limit.
This is an experimental profile, not a claim of complete silicon equivalence.
"""
import hashlib
import json
from pathlib import Path
import re
import shutil
import sys

# The five files as they are in the Linux 7.0.14 tarball (mk-ath11k.sh pins its sha256). The
# HakiOS build tree's pins had drifted with local experiments there; the port builds the
# pristine tarball and applies the profile in transform() below.
HASHES = {
    'core.c': '89f618dc1986bd1e218b38c4555a4dd19c160c3ad38681dfb9f85324a983266f',
    'core.h': '8e284199835898c9405a904ac25e0b90c946a8748f8e0fb23d19c5e22658e86a',
    'ce.c': '4e97917f2478531f00377d7ecaabed601021284b9c79635a8216651222aa129e',
    'ce.h': 'b46cc3e5f9bce723b8f500a97dd93ddb2d156a8b6a2dded1bdb45b936929ef9d',
    'hw.c': 'b84c11bfa5ec3ea12b6908c30453a9c2b8efc09226c2091d3203ae8ac6a7a1df',
    'qmi.c': '3c560fd52bde408aa2f879902bdad973b52aeac588999ef49e54e0b1436e6d67',
}


def transform(files):
    out = dict(files)
    # Every line the driver prints goes to this tree's console, which is the only way they are seen on the phone.
    out['core.c'] = out['core.c'].replace('unsigned int ath11k_debug_mask;',
        'unsigned int ath11k_debug_mask = 0x8066;   /* mars: ATH11K_DBG_BOOT, the console is the only log */')
    out['core.h'] = out['core.h'].replace('enum ath11k_hw_rev {',
        'enum ath11k_hw_rev {\n\tATH11K_HW_QCA6490_HW10 = 100,\n\t/* Preserve upstream revision values. */')
    out['core.h'] = out['core.h'].replace('\tATH11K_HW_IPQ8074,', '\tATH11K_HW_IPQ8074 = 0,', 1)
    start = files['core.c'].index('\n\t{\n\t\t.name = "wcn6855 hw2.0"')
    end = files['core.c'].index('\n\t},', start) + len('\n\t},')
    profile = files['core.c'][start:end]
    for old, new in (
        ('wcn6855 hw2.0', 'qca6490 hw1.0 (lemonade)'),
        ('ATH11K_HW_WCN6855_HW20', 'ATH11K_HW_QCA6490_HW10'),
        ('WCN6855/hw2.0', 'QCA6490/hw1.0'),
        ('ath11k_host_ce_config_qca6390', 'ath11k_host_ce_config_qca6490'),
        ('ath11k_target_ce_config_wlan_qca6390', 'ath11k_target_ce_config_wlan_qca6490'),
        ('.internal_sleep_clock = true', '.internal_sleep_clock = false'),
        ('.idle_ps = true', '.idle_ps = false'),
        ('.supports_sta_ps = true', '.supports_sta_ps = false'),
        ('.supports_suspend = true', '.supports_suspend = false'),
        ('.global_reset = true', '.global_reset = false'),
    ):
        if old not in profile:
            raise ValueError('Pinned profile field missing: ' + old)
        profile = profile.replace(old, new)
    out['core.c'] = files['core.c'][:start] + profile + files['core.c'][start:]
    # Every line the driver prints goes to this tree's console, which is the only way they are seen on the phone.
    out['core.c'] = out['core.c'].replace('unsigned int ath11k_debug_mask;',
        'unsigned int ath11k_debug_mask = 0x8066;   /* mars: ATH11K_DBG_BOOT, the console is the only log */')
    for name, symbol, field in (
        ('ce.c', 'ath11k_host_ce_config_qca6390', r'(\.src_sz_max = )2048'),
        ('hw.c', 'ath11k_target_ce_config_wlan_qca6390', r'(\.nbytes_max = __cpu_to_le32\()2048'),
    ):
        text = files[name]
        match = re.search(r'const struct \w+ ' + symbol + r'\[\] = \{.*?\n\};', text, re.S)
        if not match:
            raise ValueError('Pinned CE table missing')
        table = match[0].replace(symbol, symbol.replace('qca6390', 'qca6490'))
        a = table.index('/* CE2:'); b = table.index('/* CE3:', a)
        ce2, count = re.subn(field, r'\g<1>3200', table[a:b])
        if count != 1:
            raise ValueError('Unexpected CE2 layout')
        table = table[:a] + ce2 + table[b:]
        if name == 'ce.c':
            for label, following, old, new in (
                ('CE0', 'CE1', '.src_nentries = 16', '.src_nentries = 32'),
                ('CE1', 'CE2', '.dest_nentries = 512', '.dest_nentries = 32'),
                ('CE2', 'CE3', '.dest_nentries = 512', '.dest_nentries = 32'),
                ('CE4', 'CE5', '.src_nentries = 2048', '.src_nentries = 256'),
                ('CE5', 'CE6', '.dest_nentries = 512', '.dest_nentries = 32'),
            ):
                a = table.index('/* ' + label + ':'); b = table.index('/* ' + following + ':', a)
                section, count = re.subn(old, new, table[a:b])
                if count != 1:
                    raise ValueError('Unexpected ' + label + ' layout')
                table = table[:a] + section + table[b:]
            a = table.index('/* CE7:'); b = table.index('/* CE8:', a)
            table = table[:a] + '''/* CE7: host-to-host only on this target */
	{
		.flags = CE_ATTR_FLAGS | CE_ATTR_DIS_INTR,
		.src_nentries = 0,
		.src_sz_max = 0,
		.dest_nentries = 0,
	},

''' + table[b:]
        out[name] = text[:match.end()] + '\n\n' + table + text[match.end():]
    for name, symbol in (('ce.h', 'ath11k_host_ce_config_qca6390'),
                         ('core.h', 'ath11k_target_ce_config_wlan_qca6390')):
        text = out[name]
        declaration = re.search(r'extern const struct \w+ ' + symbol + r'\[\];', text)[0]
        out[name] = text.replace(declaration, declaration + '\n' + declaration.replace('qca6390', 'qca6490'))
    # The radio's two QMI target-memory blocks (6,160,384 bytes type 1 and 3,801,088
    # bytes type 4) are the two windows the kernel mapped for the radio before the
    # driver starts.  dma_alloc_coherent would take them out of the 7 MB rings area
    # and never give them back (the Linux layer does not free), starving the data
    # path's 2 MB link descriptors.  Ask the kernel for the already-mapped windows
    # first, exactly as the vendor stack hands its reserved memory over.
    qmi = out['qmi.c']
    include = '#include <linux/of_irq.h>\n'
    if include not in qmi:
        raise ValueError('Pinned qmi.c include anchor missing')
    qmi = qmi.replace(include,
        include + '\nextern void *hakios_qmi_fw_mem(unsigned index, unsigned size, unsigned long long *address);\n', 1)
    alloc = ('\t\tchunk->vaddr = dma_alloc_coherent(ab->dev,\n'
             '\t\t\t\t\t\t  chunk->size,\n'
             '\t\t\t\t\t\t  &chunk->paddr,\n'
             '\t\t\t\t\t\t  GFP_KERNEL | __GFP_NOWARN);\n')
    if alloc not in qmi:
        raise ValueError('Pinned qmi.c allocation anchor missing')
    qmi = qmi.replace(alloc,
        '\t\t{\n'
        '\t\t\tunsigned long long hakios_addr = 0;\n'
        '\t\t\tvoid *hakios_mem = hakios_qmi_fw_mem(i, chunk->size, &hakios_addr);\n'
        '\t\t\tif (hakios_mem) {\n'
        '\t\t\t\tchunk->vaddr = hakios_mem;\n'
        '\t\t\t\tchunk->paddr = (dma_addr_t)hakios_addr;\n'
        '\t\t\t} else {\n'
        '\t\t\t\tchunk->vaddr = dma_alloc_coherent(ab->dev,\n'
        '\t\t\t\t\t\t\t\t  chunk->size,\n'
        '\t\t\t\t\t\t\t\t  &chunk->paddr,\n'
        '\t\t\t\t\t\t\t\t  GFP_KERNEL | __GFP_NOWARN);\n'
        '\t\t\t}\n'
        '\t\t}\n', 1)
    out['qmi.c'] = qmi
    return out


def main():
    source, output = map(Path, sys.argv[1:])
    if source.resolve() == output.resolve():
        raise SystemExit('A separate output tree is required')
    files = {}
    for name, expected in HASHES.items():
        data = (source / 'ath11k' / name).read_bytes()
        if hashlib.sha256(data).hexdigest() != expected:
            raise SystemExit('Source differs from pinned Linux 7.0.14: ' + name)
        files[name] = data.decode()
    stamp = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    if (output / '.hakios-pcie-profile').exists() and (output / '.hakios-pcie-profile').read_text() == stamp:
        return
    shutil.copytree(source, output, dirs_exist_ok=True)
    for name, data in transform(files).items():
        (output / 'ath11k' / name).write_text(data)
    (output / '.hakios-pcie-profile').write_text(stamp)
    (output / '.lemonade-provenance.json').write_text(json.dumps({'linux': '7.0.14', 'inputs': HASHES,
        'profile': 'QCA6490 major 1 (mars)', 'script_sha256': stamp, 'hardware_acceptance': 'separate'}, indent=2) + '\n')


if __name__ == '__main__':
    main()
