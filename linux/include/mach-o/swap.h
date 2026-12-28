#pragma once
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach-o/reloc.h>
/* Both the computer and the phone are little-endian, so nothing is ever swapped. */
#define swap_mach_header(...) abort()
#define swap_mach_header_64(...) abort()
#define swap_segment_command(...) abort()
#define swap_segment_command_64(...) abort()
#define swap_symtab_command(...) abort()
#define swap_uuid_command(...) abort()
#define swap_nlist(...) abort()
#define swap_nlist_64(...) abort()
