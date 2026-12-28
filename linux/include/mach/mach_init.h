#pragma once
#define mach_vm_round_page(x) (((uint64_t)(x) + 4095) & ~(uint64_t)4095)
