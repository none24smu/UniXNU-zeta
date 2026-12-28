// SPDX-License-Identifier: BSD-2-Clause-Patent
// A command shell in the kernel on the USB log (zeta-shell=1, the default; zeta-shell=0 leaves it out). The host writes
// "<id> <command> [arguments]\n" to the log's OUT endpoint (scripts/zeta-shell.py through capture-usb-log.py's send file);
// UniXNU native-dwc3-console.c keeps the bytes for unixnu_dwc3_read. Every reply line is "@z<id>|<text>" and the reply
// ends with "@z<id>.<status>", so the host can pick its reply out of the interleaved log. It runs in its own kernel thread,
// so it works while userland is stuck, and needs nothing signed: processes, files of the root and Data volumes, sysctls,
// physical memory, MMIO and the I/O Registry (ZetaShellIo.cpp) can be read, and changed, without a rebuild or a reboot.
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/uio.h>
#include <sys/uio_internal.h>
#include <sys/xattr.h>
#include <sys/fcntl.h>
#include <sys/sysctl.h>
#include <sys/signal.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>

// sys/systm.h's: it needs the BSD prefix header for its lock configuration, which these units are built without.
extern int printf(const char *, ...) __attribute__((format(printf, 1, 2)));
extern int snprintf(char *, size_t, const char *, ...) __attribute__((format(printf, 3, 4)));
extern int vsnprintf(char *, size_t, const char *, va_list) __attribute__((format(printf, 3, 0)));
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern void IOSleep(unsigned int milliseconds);
extern uint64_t mach_absolute_time(void);
extern task_t proc_task(proc_t);
// xnu-12377 kern_proc.c (proc.h declares it only outside XNU_KERNEL_PRIVATE).
extern const char *proc_best_name(proc_t);
extern int kernel_sysctlbyname(const char *, void *, size_t *, void *, size_t);
extern uint64_t get_task_phys_footprint(task_t);
extern int unlink1(vfs_context_t, vnode_t, user_addr_t, enum uio_seg, int);
extern int native_owner_mkdir_gpu_path(const char *) __attribute__((weak_import));
extern unsigned long long ml_phys_read_double_64(unsigned long long paddr);
// xnu-12377 machine_routines.c: ml_io_map allocates KMA_PERMANENT, so ml_io_unmap of it panics ("Attempting to remove permanent
// VM map entry", bis2); a mapping the shell drops again comes from ml_io_map_unmappable.
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
#define SHELL_VM_WIMG_IO 0x7 // osfmk/arm/memory_types.h VM_WIMG_IO
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
// xnu-12377 vm_resident.c: the kernel's page mask (16 KiB pages here; a 4 KiB unmap panicked in write_pte_fast, bis3).
extern vm_size_t page_mask;

// A device range mapped whole pages at a time, for one command.
struct io_window {vm_offset_t base; vm_size_t size;};
static volatile uint32_t *io_open(struct io_window *window, uint64_t phys, uint64_t length) {
    const uint64_t first = phys & ~(uint64_t)page_mask;
    window->size = (vm_size_t)(((phys + length + page_mask) & ~(uint64_t)page_mask) - first);
    window->base = ml_io_map_unmappable((vm_offset_t)first, window->size, SHELL_VM_WIMG_IO);
    return window->base ? (volatile uint32_t *)(window->base + (phys - first)) : NULL;
}
static void io_close(struct io_window *window) {
    if (window->base) ml_io_unmap(window->base, window->size);
}
extern processor_t cpu_to_processor(int cpu);
extern kern_return_t processor_exit_from_user(processor_t);
extern kern_return_t processor_start_from_user(processor_t);
// xnu-12377 sched_prim.c.
extern processor_t thread_bind(processor_t);
extern wait_result_t thread_block(thread_continue_t);
// xnu-12377 proc_internal.h.
extern void proc_iterate(unsigned int, int (*)(proc_t, void *), void *, int (*)(proc_t, void *), void *);
#define SHELL_PROC_RETURNED 0
#define SHELL_PROC_ALLPROCLIST (1U << 0)
#define SHELL_PROC_NOWAITTRANS (1U << 2)
// UniXNU native-dwc3-console.c; absent from a kernel without the USB console.
extern unsigned int unixnu_dwc3_read(uint8_t *, unsigned int) __attribute__((weak_import));
extern unsigned int unixnu_dwc3_backlog(void) __attribute__((weak_import));
extern volatile uint64_t unixnu_dwc3_received_dropped __attribute__((weak_import));
// ZetaShellIo.cpp.
extern int zeta_hid_power_key(void) __attribute__((weak_import));
extern int zeta_adsp_shell(int argc, char **argv) __attribute__((weak_import));   /* ZetaAdsp.c */
extern int zeta_hardware_shell(int argc, char **argv) __attribute__((weak_import)); /* ZetaHardware.c */
extern void zeta_hardware_start(void) __attribute__((weak_import));
extern void zeta_panel_brightness(unsigned level);   // DsiPanel.cpp
extern unsigned zeta_panel_brightness_now(void);
// ZetaBattery.c
struct zeta_battery_state {
	uint32_t size;
	int32_t percent_hundredths, voltage_uv, current_ua, temperature_hundredths;
	int32_t present, external, status;
	int32_t charge_uah, full_uah, design_uah, cycles;
	int32_t usb_type, usb_voltage_uv, usb_current_ua;
};
extern bool zeta_battery_last(struct zeta_battery_state *b);
#define ZETA_BATTERY_PACKS 2
struct zeta_battery_pack {
    uint32_t size;
    int32_t values[10];
    uint32_t good, block_size;
    uint8_t block[280];
};
extern bool zeta_battery_pack_last(unsigned index, struct zeta_battery_pack *pack);
extern int64_t zeta_clock(int64_t set);   // CpuFreqProbe.cpp
extern void zeta_touch_switch_test(unsigned rounds) __attribute__((weak_import));   // TouchProbe.cpp
extern void native_touch_finger(int x, int y, int x2, int y2, unsigned ms) __attribute__((weak_import));   // TouchProbe.cpp
extern int zeta_gpu_shell(int argc, char **argv) __attribute__((weak_import));   // GpuWatch.inc
extern unsigned zeta_panel_hz(unsigned hz) __attribute__((weak_import));
extern unsigned zeta_pace_policy(int policy) __attribute__((weak_import));
extern const char *zeta_pace_state(void) __attribute__((weak_import));
extern int zeta_wifi_try(const char *password) __attribute__((weak_import));     // wifi/hakios.apple80211.c
extern void zeta_scan(int set, uint64_t out[5]) __attribute__((weak_import));
extern void zeta_screen_picture(void) __attribute__((weak_import));   // NativeLegacyDisplay.cpp
extern int zeta_frames_shell(unsigned count) __attribute__((weak_import));   // NativeLegacyDisplay.cpp
extern int zeta_shell_ioreg(const char *root, unsigned depth) __attribute__((weak_import));
extern int zeta_shell_props(const char *name, unsigned index) __attribute__((weak_import));
// UniXNU ArmCpu (patches/drivers/ArmCpu-12377-smp-start.patch).
extern int armcpu_start_pending(unsigned id) __attribute__((weak_import));
extern volatile uint32_t armcpu_smp_running __attribute__((weak_import));
extern volatile uint32_t armcpu_quiesce_calls __attribute__((weak_import));
extern volatile uint32_t armcpu_halt_calls __attribute__((weak_import));

extern int zeta_cpu_sample(unsigned int ms, int pid, const char *touch);   // ZetaProfile.c
extern int zeta_cpu_count(unsigned int ms, int user, const uint32_t *events, unsigned int number);
extern int zeta_cpu_cache(int core, unsigned megabytes);
extern int zeta_trace(unsigned int ms, unsigned int events, const char *filter, const char *path, const char *touch);

static unsigned reply_id;

// Wait while the USB output ring is over half full: a long reply then slows down instead of dropping log text.
static void wait_for_room(void) {
    if (!unixnu_dwc3_backlog) return;
    for (unsigned i = 0; i < 1000 && unixnu_dwc3_backlog() > 16384; ++i) IOSleep(2);
}

// The kernel printf keeps 255 bytes of one call and drops the rest, newline included: a longer line goes out in 220-byte pieces.
__attribute__((format(printf, 1, 2))) void zeta_shell_line(const char *format, ...) {
    char line[1024];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(line, sizeof line, format, arguments);
    va_end(arguments);
    const size_t length = strlen(line);
    size_t at = 0;
    do {
        wait_for_room();
        printf("@z%u|%.220s\n", reply_id, line + at);
        at += 220;
    } while (at < length);
}

static unsigned long long number(const char *text, int *ok) {
    unsigned long long value = 0;
    unsigned base = 10;
    *ok = text && *text;
    if (!*ok) return 0;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) base = 16, text += 2;
    else if (text[0] == '0' && text[1]) base = 8, ++text;
    for (; *text; ++text) {
        unsigned digit = (*text >= '0' && *text <= '9') ? (unsigned)(*text - '0') :
            (*text >= 'a' && *text <= 'f') ? (unsigned)(*text - 'a' + 10) : (*text >= 'A' && *text <= 'F') ? (unsigned)(*text - 'A' + 10) : 99;
        if (digit >= base) {*ok = 0; return 0;}
        value = value * base + digit;
    }
    return value;
}

// ---- processes ----
static int every_process(proc_t p, void *arg) {(void)p; (void)arg; return 1;}
static int process_row(proc_t p, void *arg) {
    (void)arg;
    task_t task = proc_task(p);
    zeta_shell_line("%6d %6d %8llu %s", proc_pid(p), proc_ppid(p), task ? get_task_phys_footprint(task) / 1024 : 0ULL, proc_best_name(p));
    return SHELL_PROC_RETURNED;
}
static int ps(void) {
    zeta_shell_line("   pid   ppid  foot-KB name");
    proc_iterate(SHELL_PROC_ALLPROCLIST | SHELL_PROC_NOWAITTRANS, process_row, NULL, every_process, NULL);
    return 0;
}

// ---- files ----
// VNOP_READDIR without VNODE_READDIR_EXTENDED: the 32-bit inode dirent of bsd/sys/dirent.h.
struct shell_dirent {
    uint32_t d_ino;
    uint16_t d_reclen;
    uint8_t d_type;
    uint8_t d_namlen;
    char d_name[256];
};

static const char *base_name(const char *path) {
    const char *name = path;
    for (const char *p = path; *p; ++p) if (*p == '/') name = p + 1;
    return name;
}

static int file_stat(const char *path, vfs_context_t context, int quiet_name) {
    vnode_t vp = NULLVP;
    int error = vnode_lookup(path, 0, &vp, context);
    if (error) {zeta_shell_line("%s: error %d", path, error); return error;}
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_gid);
    error = vnode_getattr(vp, &va, context);
    const char type = vnode_isdir(vp) ? 'd' : vnode_islnk(vp) ? 'l' : vnode_isreg(vp) ? '-' : '?';
    if (error) zeta_shell_line("%s: getattr error %d", path, error);
    else zeta_shell_line("%c%04o %4u %4u %10llu %s", type, (unsigned)(va.va_mode & 07777), va.va_uid, va.va_gid,
                         (unsigned long long)va.va_data_size, quiet_name ? base_name(path) : path);
    vnode_put(vp);
    return error;
}

/* The protection class a file or folder carries (vfs/kpi_vfs.c), 1 A, 2 B, 3 C, 4 D, 7 CX; a folder's 0 is none */
extern int vn_getxattr(vnode_t, const char *, uio_t, size_t *, int, vfs_context_t);
static void file_class(const char *path, vfs_context_t context) {
    vnode_t vp = NULLVP;
    if (vnode_lookup(path, 0, &vp, context)) return;
    uint32_t value = 0;
    char buffer[UIO_SIZEOF(1)] __attribute__((aligned(8)));
    size_t length = 0;
    uio_t uio = uio_createwithbuffer(1, 0, UIO_SYSSPACE, UIO_READ, buffer, sizeof(buffer));
    int error = uio_addiov(uio, CAST_USER_ADDR_T(&value), sizeof(value));
    if (!error) error = vn_getxattr(vp, "com.apple.system.protection-class", uio, &length, XATTR_NOSECURITY, context);
    if (error) zeta_shell_line("protection class: none of its own (%d)", error);
    else zeta_shell_line("protection class: %u", value);
    vnode_put(vp);
}

static int list(const char *path, int detail) {
    vfs_context_t context = vfs_context_create(NULL);
    vnode_t vp = NULLVP;
    int error = vnode_lookup(path, 0, &vp, context);
    if (error) {zeta_shell_line("%s: error %d", path, error); vfs_context_rele(context); return error;}
    if (!vnode_isdir(vp)) {
        vnode_put(vp);
        error = file_stat(path, context, 0);
        vfs_context_rele(context);
        return error;
    }
    static char buffer[8192];
    static char child[1024];
    off_t offset = 0;
    int eof = 0;
    unsigned entries = 0;
    while (!eof && !error) {
        uio_t uio = uio_create(1, offset, UIO_SYSSPACE, UIO_READ);
        uio_addiov(uio, (user_addr_t)(uintptr_t)buffer, sizeof buffer);
        int count = 0;
        error = VNOP_READDIR(vp, uio, 0, &eof, &count, context);
        const size_t got = sizeof buffer - (size_t)uio_resid(uio);
        offset = uio_offset(uio);
        uio_free(uio);
        if (error || !got) break;
        for (size_t at = 0; at + 8 <= got;) {
            const struct shell_dirent *entry = (const struct shell_dirent *)(void *)(buffer + at);
            if (!entry->d_reclen) break;
            at += entry->d_reclen;
            char name[256];
            const unsigned length = entry->d_namlen < 255 ? entry->d_namlen : 255;
            memcpy(name, entry->d_name, length);
            name[length] = 0;
            if (!entry->d_ino || !strcmp(name, ".") || !strcmp(name, "..")) continue;
            ++entries;
            if (detail) {
                snprintf(child, sizeof child, "%s%s%s", path, path[strlen(path) - 1] == '/' ? "" : "/", name);
                file_stat(child, context, 1);
            } else zeta_shell_line("%c %s", entry->d_type == 4 ? 'd' : entry->d_type == 10 ? 'l' : entry->d_type == 8 ? '-' : '?', name);
        }
    }
    zeta_shell_line("%u entries%s", entries, error ? " (readdir error)" : "");
    vnode_put(vp);
    vfs_context_rele(context);
    return error;
}

static const char base64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// cat: text, non-printing bytes as '.'; hex: 16 bytes a line; get: base64, 168 bytes (224 characters) a line, for the host.
enum dump_kind {kText, kHex, kBase64};
static int dump(const char *path, unsigned long long offset, unsigned long long length, enum dump_kind kind) {
    vfs_context_t context = vfs_context_create(NULL);
    vnode_t vp = NULLVP;
    int error = vnode_open(path, FREAD, 0, 0, &vp, context);
    if (error) {zeta_shell_line("%s: open error %d", path, error); vfs_context_rele(context); return error;}
    static char buffer[4096];
    char line[400];
    unsigned used = 0;
    unsigned long long done = 0;
    while (done < length) {
        const int want = (int)((length - done) < (kind == kBase64 ? 168 * 24 : sizeof buffer) ? (length - done) : (kind == kBase64 ? 168 * 24 : sizeof buffer));
        int resid = 0;
        error = vn_rdwr(UIO_READ, vp, buffer, want, (off_t)(offset + done), UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(context), &resid,
                        vfs_context_proc(context));
        const int got = want - resid;
        if (error || got <= 0) break;
        if (kind == kHex) {
            for (int at = 0; at < got; at += 16) {
                int n = snprintf(line, sizeof line, "%08llx ", offset + done + (unsigned long long)at);
                for (int i = 0; i < 16; ++i) n += at + i < got ? snprintf(line + n, sizeof line - (size_t)n, " %02x", (uint8_t)buffer[at + i]) : snprintf(line + n, sizeof line - (size_t)n, "   ");
                n += snprintf(line + n, sizeof line - (size_t)n, "  ");
                for (int i = 0; i < 16 && at + i < got; ++i) line[n++] = (buffer[at + i] >= 32 && buffer[at + i] < 127) ? buffer[at + i] : '.';
                line[n] = 0;
                zeta_shell_line("%s", line);
            }
        } else if (kind == kBase64) {
            for (int at = 0; at < got; at += 168) {
                const int chunk = got - at < 168 ? got - at : 168;
                int n = 0;
                for (int i = 0; i < chunk; i += 3) {
                    const uint32_t v = ((uint32_t)(uint8_t)buffer[at + i] << 16) | (i + 1 < chunk ? (uint32_t)(uint8_t)buffer[at + i + 1] << 8 : 0) |
                                       (i + 2 < chunk ? (uint8_t)buffer[at + i + 2] : 0);
                    line[n++] = base64[(v >> 18) & 63];
                    line[n++] = base64[(v >> 12) & 63];
                    line[n++] = i + 1 < chunk ? base64[(v >> 6) & 63] : '=';
                    line[n++] = i + 2 < chunk ? base64[v & 63] : '=';
                }
                line[n] = 0;
                zeta_shell_line("%s", line);
            }
        } else {
            for (int i = 0; i < got; ++i) {
                const char c = buffer[i];
                if (c == '\n' || used == 200) {line[used] = 0; zeta_shell_line("%s", line); used = 0; if (c == '\n') continue;}
                line[used++] = (c >= 32 && c < 127) || c == '\t' ? c : '.';
            }
        }
        done += (unsigned long long)got;
        if (got < want) break;
    }
    if (kind == kText && used) {line[used] = 0; zeta_shell_line("%s", line);}
    if (kind == kBase64) zeta_shell_line("bytes %llu", done);
    vnode_close(vp, FREAD, context);
    vfs_context_rele(context);
    return error;
}

static int decode_base64(const char *text, uint8_t *out, size_t capacity, size_t *length) {
    uint32_t value = 0;
    unsigned bits = 0;
    size_t n = 0;
    for (; *text && *text != '='; ++text) {
        const char c = *text;
        const int digit = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 :
                          c == '+' ? 62 : c == '/' ? 63 : -1;
        if (digit < 0) return EINVAL;
        value = (value << 6) | (uint32_t)digit;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n == capacity) return E2BIG;
            out[n++] = (uint8_t)(value >> bits);
        }
    }
    *length = n;
    return 0;
}

// put <path> <offset> <base64>: offset 0 creates or truncates the file (mode 0644, owner root), later chunks write at offset.
static int put(const char *path, const char *offset_text, const char *data) {
    int ok;
    const unsigned long long offset = number(offset_text, &ok);
    if (!ok || !data) {zeta_shell_line("usage: put <path> <offset> <base64>"); return EINVAL;}
    static uint8_t bytes[3072];
    size_t length = 0;
    int error = decode_base64(data, bytes, sizeof bytes, &length);
    if (error) {zeta_shell_line("bad base64 (%d)", error); return error;}
    vfs_context_t context = vfs_context_create(NULL);
    vnode_t vp = NULLVP;
    const int mode = FWRITE | (offset ? 0 : (O_CREAT | O_TRUNC));
    error = vnode_open(path, mode, 0644, 0, &vp, context);
    if (error) {zeta_shell_line("%s: open error %d", path, error); vfs_context_rele(context); return error;}
    int resid = 0;
    error = vn_rdwr(UIO_WRITE, vp, (caddr_t)bytes, (int)length, (off_t)offset, UIO_SYSSPACE, IO_NOAUTH | IO_SYNC, vfs_context_ucred(context), &resid,
                    vfs_context_proc(context));
    vnode_close(vp, FWRITE, context);
    vfs_context_rele(context);
    zeta_shell_line("wrote %zu at %llu%s", length - (size_t)resid, offset, error ? " (error)" : "");
    return error;
}

static int set_owner_or_mode(const char *path, const char *first, const char *second, int mode_only) {
    int ok1, ok2 = 1;
    const unsigned long long a = number(first, &ok1), b = mode_only ? 0 : number(second, &ok2);
    if (!ok1 || !ok2) {zeta_shell_line(mode_only ? "usage: chmod <path> <octal mode>" : "usage: chown <path> <uid> <gid>"); return EINVAL;}
    vfs_context_t context = vfs_context_create(NULL);
    vnode_t vp = NULLVP;
    int error = vnode_lookup(path, 0, &vp, context);
    if (!error) {
        struct vnode_attr va;
        VATTR_INIT(&va);
        if (mode_only) VATTR_SET(&va, va_mode, (mode_t)a);
        else {VATTR_SET(&va, va_uid, (uid_t)a); VATTR_SET(&va, va_gid, (gid_t)b);}
        error = vnode_setattr(vp, &va, context);
        vnode_put(vp);
    }
    vfs_context_rele(context);
    if (!error) file_stat(path, vfs_context_current(), 0);
    else zeta_shell_line("%s: error %d", path, error);
    return error;
}

static int remove_file(const char *path) {
    vfs_context_t context = vfs_context_create(NULL);
    const int error = unlink1(context, NULLVP, (user_addr_t)(uintptr_t)path, UIO_SYSSPACE, 0);
    vfs_context_rele(context);
    zeta_shell_line("%s: %s %d", path, error ? "error" : "removed", error);
    return error;
}

// ---- kernel state ----
static int sysctl_command(const char *name, const char *value_text) {
    static uint8_t value[1024];
    size_t length = sizeof value;
    int error;
    if (value_text) {
        int ok;
        const unsigned long long wanted = number(value_text, &ok);
        int as_int = (int)wanted;
        if (!ok) {zeta_shell_line("value must be a number"); return EINVAL;}
        error = kernel_sysctlbyname(name, value, &length, &as_int, sizeof as_int);
    } else error = kernel_sysctlbyname(name, value, &length, NULL, 0);
    if (error) {zeta_shell_line("%s: error %d", name, error); return error;}
    int printable = length > 0;
    for (size_t i = 0; i < length; ++i) if ((value[i] < 32 || value[i] > 126) && !(value[i] == 0 && i == length - 1)) printable = 0;
    if (length == 4 && !printable) zeta_shell_line("%s = %d (%#x)", name, *(int32_t *)(void *)value, *(uint32_t *)(void *)value);
    else if (length == 8 && !printable) zeta_shell_line("%s = %lld (%#llx)", name, *(long long *)(void *)value, *(unsigned long long *)(void *)value);
    else if (printable) {value[length < sizeof value ? length : sizeof value - 1] = 0; zeta_shell_line("%s = %s", name, (const char *)value);}
    else for (size_t at = 0; at < length; at += 32) {
        char line[100];
        int n = 0;
        for (size_t i = at; i < length && i < at + 32; ++i) n += snprintf(line + n, sizeof line - (size_t)n, "%02x", value[i]);
        zeta_shell_line("%s[%zu] %s", name, at, line);
    }
    return 0;
}

// phys: DRAM through the physical aperture. mmio: a device page mapped for the read; an address the hypervisor or TZ owns
// (the APSS watchdog at 0x17c10000) stalls the CPU, so only read registers whose owner is known.
static int memory(const char *address_text, const char *count_text, int device) {
    int ok, ok2 = 1;
    const unsigned long long address = number(address_text, &ok);
    unsigned long long count = count_text ? number(count_text, &ok2) : 1;
    if (!ok || !ok2 || (address & 3)) {zeta_shell_line("usage: %s <address, 4-byte aligned> [words]", device ? "mmio" : "phys"); return EINVAL;}
    if (count > 256) count = 256;
    if (!device) {
        for (unsigned long long i = 0; i < count; i += 2)
            zeta_shell_line("%010llx %016llx", address + i * 4, ml_phys_read_double_64((address + i * 4) & ~7ULL));
        return 0;
    }
    struct io_window window;
    volatile uint32_t *const words = io_open(&window, address, count * 4);
    if (!words) {zeta_shell_line("map failed"); return ENOMEM;}
    for (unsigned long long i = 0; i < count; i += 4) {
        char line[100];
        int n = snprintf(line, sizeof line, "%010llx", address + i * 4);
        for (unsigned long long j = i; j < count && j < i + 4; ++j)
            n += snprintf(line + n, sizeof line - (size_t)n, " %08x", words[j]);
        zeta_shell_line("%s", line);
    }
    io_close(&window);
    return 0;
}

// poke <pa> <value>: one 32-bit device write and nothing else. mmiow reads the register back; the stock watchdog driver
// (qcom_soc_wdt.c) only writes the APSS watchdog, and every read of it so far faulted (UEFI, zeta-soc bit 4).
static int poke(const char *address_text, const char *value_text) {
    int ok, ok2;
    const unsigned long long address = number(address_text, &ok), value = number(value_text, &ok2);
    if (!ok || !ok2 || (address & 3)) {zeta_shell_line("usage: poke <address, 4-byte aligned> <value>"); return EINVAL;}
    struct io_window window;
    volatile uint32_t *const word = io_open(&window, address, 4);
    if (!word) {zeta_shell_line("map failed"); return ENOMEM;}
    *word = (uint32_t)value;
    __asm__ volatile("dsb sy" ::: "memory");
    io_close(&window);
    zeta_shell_line("%010llx <- %08x", address, (uint32_t)value);
    return 0;
}

static int mmio_write(const char *address_text, const char *value_text) {
    int ok, ok2;
    const unsigned long long address = number(address_text, &ok), value = number(value_text, &ok2);
    if (!ok || !ok2 || (address & 3)) {zeta_shell_line("usage: mmiow <address, 4-byte aligned> <value>"); return EINVAL;}
    struct io_window window;
    volatile uint32_t *const word = io_open(&window, address, 4);
    if (!word) {zeta_shell_line("map failed"); return ENOMEM;}
    *word = (uint32_t)value;
    __asm__ volatile("dsb sy" ::: "memory");
    zeta_shell_line("%010llx <- %08x, reads %08x", address, (uint32_t)value, *word);
    io_close(&window);
    return 0;
}

// spmi <sid> <address> [bytes]: PMIC registers through the SPMI arbiter v5 observer channel of EE 0, as the stock HLOS reads them
// (msm-5.4 spmi-pmic-arb.c): the APID map at core 0xc440000+0x900+4n holds each PPID in bits 8..19; the channel at observer
// 0xe600000+0x80*apid takes CMD (EXT_READL 1 <<27 | address low byte <<4 | bytes-1), sets STATUS bit 0 when done (1 fail,
// 2 denied, 3 dropped) and returns RDATA0/1 at 0x18/0x1c.
int zeta_spmi_get(unsigned sid, unsigned address, unsigned count, uint8_t *bytes) {
    const unsigned ppid = sid << 8 | address >> 8;
    struct io_window window;
    volatile uint32_t *const map = io_open(&window, 0xc440900, 0x800);
    if (!map) return ENOMEM;
    int apid = -1;
    for (unsigned n = 0; n < 0x200 && apid < 0; ++n) {
        const uint32_t entry = map[n];
        if (entry && ((entry >> 8) & 0xfff) == ppid) apid = (int)n;
    }
    io_close(&window);
    if (apid < 0) return ENODEV;
    volatile uint32_t *const channel = io_open(&window, 0xe600000 + 0x80 * (unsigned)apid, 0x20);
    if (!channel) return ENOMEM;
    channel[0] = 1U << 27 | (address & 0xff) << 4 | (count - 1);
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t status = 0;
    const uint64_t deadline = mach_absolute_time() + 19200 * 10; // 10 ms
    while (!((status = channel[2]) & 1) && mach_absolute_time() < deadline) {}
    const uint32_t data[2] = {channel[6], channel[7]};
    io_close(&window);
    if ((status & 0xf) != 1) return EIO;
    for (unsigned i = 0; i < count; ++i) bytes[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
    return 0;
}

static int spmi_read(const char *sid_text, const char *address_text, const char *count_text) {
    int ok1, ok2, ok3 = 1;
    const unsigned sid = (unsigned)number(sid_text, &ok1), address = (unsigned)number(address_text, &ok2);
    const unsigned count = count_text ? (unsigned)number(count_text, &ok3) : 1;
    if (!ok1 || !ok2 || !ok3 || sid > 15 || address > 0xffff || count < 1 || count > 8) {
        zeta_shell_line("usage: spmi <sid 0..15> <address> [bytes 1..8]");
        return EINVAL;
    }
    uint8_t bytes[8];
    const int error = zeta_spmi_get(sid, address, count, bytes);
    if (error) {zeta_shell_line("sid %u %#x: error %d", sid, address, error); return error;}
    char text[40];
    int used = 0;
    for (unsigned i = 0; i < count; ++i) used += snprintf(text + used, sizeof text - (size_t)used, " %02x", bytes[i]);
    zeta_shell_line("sid %u %#06x:%s", sid, address, text);
    return 0;
}

// smc/hvc <function id> [x1] [x2] [x3]: one SMCCC call to TZ or the hypervisor (Haven/Gunyah), its x0..x3 printed. A call that the
// firmware treats as fatal resets the phone, as from any kernel code.
static int firmware_call(int hypervisor, int argc, char **argv) {
    uint64_t value[4] = {0};
    for (int i = 0; i < 4 && i + 1 < argc; ++i) {
        int ok;
        value[i] = number(argv[i + 1], &ok);
        if (!ok) {zeta_shell_line("usage: %s <function id> [x1] [x2] [x3]", hypervisor ? "hvc" : "smc"); return EINVAL;}
    }
    register uint64_t x0 __asm__("x0") = value[0], x1 __asm__("x1") = value[1], x2 __asm__("x2") = value[2], x3 __asm__("x3") = value[3];
    if (hypervisor)
        __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
                         "x14", "x15", "x16", "x17", "memory");
    else
        __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
                         "x14", "x15", "x16", "x17", "memory");
    zeta_shell_line("%s %#llx -> x0 %#llx (%lld) x1 %#llx x2 %#llx x3 %#llx", hypervisor ? "hvc" : "smc", (unsigned long long)value[0],
                    (unsigned long long)x0, (long long)x0, (unsigned long long)x1, (unsigned long long)x2, (unsigned long long)x3);
    return 0;
}

// cpu off|on <n>: take a core out of scheduling and power it down (processor_exit_from_user), or bring it back.
static int cpu_command(const char *what, const char *which) {
    int ok;
    const int cpu = (int)number(which, &ok);
    const int off = !strcmp(what, "off");
    if (!ok || cpu <= 0 || cpu > 7 || (!off && strcmp(what, "on"))) {zeta_shell_line("usage: cpu off|on <1..7>"); return EINVAL;}
    const processor_t processor = cpu_to_processor(cpu);
    if (!processor) {zeta_shell_line("cpu %d: no processor", cpu); return ENODEV;}
    const kern_return_t result = off ? processor_exit_from_user(processor) : processor_start_from_user(processor);
    zeta_shell_line("cpu %d %s -> %d", cpu, what, result);
    return result ? EIO : 0;
}

// smp [n]: start queued core n alone (sheng-smp-delay holds them), so a fault that follows one core's power-on shows which core
// and cluster; without n, the started-core count and the CPU driver's quiesce and halt counts (system sleep reaches those).
static int smp_command(int argc, char **argv) {
    if (!armcpu_start_pending) {zeta_shell_line("this kernel's ArmCpu cannot start one core"); return ENOTSUP;}
    if (argc < 2) {
        zeta_shell_line("running %u secondary, quiesce %u halt %u", armcpu_smp_running, armcpu_quiesce_calls, armcpu_halt_calls);
        return 0;
    }
    int ok;
    const unsigned cpu = (unsigned)number(argv[1], &ok);
    if (!ok || cpu < 1 || cpu > 7) {zeta_shell_line("usage: smp [1..7]"); return EINVAL;}
    const int result = armcpu_start_pending(cpu);
    static const char *const kResult[] = {"started", "no such slot", "not queued", "registration failed"};
    zeta_shell_line("smp %u: %s", cpu, result >= 0 && result <= 3 ? kResult[result] : "?");
    return result ? EIO : 0;
}

static int run(char *text);

// on <n> <command>: run one command on core n (the shell thread is bound there for it), for per-core firmware state.
static int on_cpu(int argc, char **argv) {
    int ok, active = 0;
    size_t size = sizeof active;
    const int cpu = (int)number(argv[1], &ok);
    if (!ok || cpu < 0 || kernel_sysctlbyname("hw.activecpu", &active, &size, NULL, 0) || cpu >= active) {
        zeta_shell_line("usage: on <0..%d> <command>", active - 1);
        return EINVAL;
    }
    const processor_t processor = cpu_to_processor(cpu);
    if (!processor) {zeta_shell_line("cpu %d: no processor", cpu); return ENODEV;}
    char text[200];
    size_t used = 0;
    for (int i = 2; i < argc; ++i) used += (size_t)snprintf(text + used, used < sizeof text ? sizeof text - used : 0, "%s%s", i > 2 ? " " : "", argv[i]);
    if (used >= sizeof text) {zeta_shell_line("command too long"); return E2BIG;}
    const processor_t previous = thread_bind(processor);
    thread_block(THREAD_CONTINUE_NULL);
    const int status = run(text);
    thread_bind(previous);
    thread_block(THREAD_CONTINUE_NULL);
    return status;
}

// regs: this core's identity, timer and exception-mask registers.
static int regs(void) {
    uint64_t mpidr, daif, cntv_ctl, cntv_cval, cntvct, cntkctl, cntfrq;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    __asm__ volatile("mrs %0, cntv_ctl_el0" : "=r"(cntv_ctl));
    __asm__ volatile("mrs %0, cntv_cval_el0" : "=r"(cntv_cval));
    // Darwin's assembler takes ';' as a comment: the instructions go on separate lines.
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(cntvct));
    __asm__ volatile("mrs %0, cntkctl_el1" : "=r"(cntkctl));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
    zeta_shell_line("mpidr %#llx daif %#llx cntv_ctl %#llx cval %#llx vct %#llx kctl %#llx frq %llu", (unsigned long long)mpidr,
                    (unsigned long long)daif, (unsigned long long)cntv_ctl, (unsigned long long)cntv_cval, (unsigned long long)cntvct,
                    (unsigned long long)cntkctl, (unsigned long long)cntfrq);
    return 0;
}

// Read the guest-visible ID registers, not an assumed physical Snapdragon ISA.
// All are base AArch64 identification registers. Do not read feature-specific
// controls (such as GCSCR_EL1) when the guest may not implement that feature.
// `on <n> isa` binds this read to an already online processor without power changes.
static int isa(void) {
    uint64_t midr, mpidr, pfr0, pfr1, isar0, isar1, isar2, mmfr0, mmfr1, mmfr2;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
    __asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(pfr1));
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    __asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(isar1));
    __asm__ volatile("mrs %0, id_aa64isar2_el1" : "=r"(isar2));
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    __asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(mmfr1));
    __asm__ volatile("mrs %0, id_aa64mmfr2_el1" : "=r"(mmfr2));
    zeta_shell_line("isa midr 0x%016llx mpidr 0x%016llx", (unsigned long long)midr, (unsigned long long)mpidr);
    zeta_shell_line("isa pfr0 0x%016llx pfr1 0x%016llx", (unsigned long long)pfr0, (unsigned long long)pfr1);
    zeta_shell_line("isa isar0 0x%016llx isar1 0x%016llx isar2 0x%016llx", (unsigned long long)isar0,
                    (unsigned long long)isar1, (unsigned long long)isar2);
    zeta_shell_line("isa mmfr0 0x%016llx mmfr1 0x%016llx mmfr2 0x%016llx", (unsigned long long)mmfr0,
                    (unsigned long long)mmfr1, (unsigned long long)mmfr2);
    return 0;
}

extern int zeta_usb_shell(int, char **) __attribute__((weak_import)); // ZetaUsbLink.c
extern void zeta_usb_link_start(void) __attribute__((weak_import));
extern void zeta_watchdog_start(void);                                  // ZetaWatchdog.c
extern bool zeta_llcc_start(void);                                      // ZetaLlcc.c
extern void zeta_panic_start(void);                                     // ZetaPanic.c
extern bool zeta_sandbox_profile(const char *);                         // ZetaSandbox.c
extern bool ZetaSmcStart(void);                                         // ZetaSmc.cpp
extern bool ZetaBatteryStart(void);                                     // ZetaBatteryIo.cpp
extern bool ZetaBacklightStart(void);                                   // ZetaBacklight.cpp
// vfs_syscalls.c: writes every volume's changes out, waiting at most 5 s
extern int sync_internal(void);
static void reboot_to_bootloader(void) {
    extern void (*zeta_before_reset)(void);
    if (zeta_before_reset) zeta_before_reset();
    // PSCI SYSTEM_RESET; the firmware set the bootloader reason before handoff (as the console's ZETA:REBOOT-BOOTLOADER).
    register uint64_t x0 __asm__("x0") = 0x84000009;
    __asm__ volatile("smc #0" : "+r"(x0) :: "x1", "x2", "x3", "memory");
}

static void help(void) {
    static const char *const lines[] = {
        "ps                         processes: pid ppid footprint name",
        "kill <pid> [signal]        signal a process (default 15; launchd restarts a daemon it keeps alive)",
        "ls <path> | ll <path>      directory names | mode uid gid size of each entry",
        "stat <path>                mode uid gid size",
        "cat <path> [off] [len]     text (64 KiB by default)",
        "hex <path> [off] [len]     hex dump (4 KiB by default)",
        "get <path> [off] [len]     base64 for the host (zeta-shell.py get/plist)",
        "put <path> <off> <b64>     write; offset 0 creates/truncates (zeta-shell.py put)",
        "rm <path>                  unlink",
        "mkdir <path>               create owner GPU package directory (0755; /private/var/ngpu only)",
        "chown <path> <uid> <gid> | chmod <path> <mode>",
        "sysctl <name> [int]        read, or set an integer",
        "phys <pa> [words] | mmio <pa> [words] | mmiow <pa> <value>",
        "spmi <sid> <addr> [n]      PMIC registers (SPMI observer channel)",
        "poke <pa> <value>          32-bit write without a read back",
        "gpu [level <n>|auto]       where the GPU jobs' time goes, its speed",
        "gpu rd <reg> [n] | gpu wr <reg> <value>   GPU registers, hexadecimal dword numbers",
        "gpu sample <ms>            which parts of the GPU work, and on which command stream",
        "gpu trace <ms> <reg>...    up to six GPU registers watched while it works, a line for each change",
        "gpu actlr stock|old        the SMMU's translation prefetch",
        "frames [n]                 the last n pictures: the time between them, and until each was on the screen",
        "gpu reset | gpu hang       reset the GPU; stop it with a bad command and see it recover",
        "gpu capture <n> | gpu stream [<word> <n>]   the command streams of the next jobs",
        "ioreg [name|class] [depth] I/O Registry service plane",
        "props <name|class> [index] properties of a registry entry",
        "smc <fid> [x1 x2 x3]       one firmware/hypervisor call (hvc! exists but resets the Duo 2)",
        "adsp [1..9|keep|stop|status] ADSP bring-up + battery manager (firmware in /private/var/tmp/)",
        "hw                         what ZetaHardware started at boot (zeta-adsp=1, hakiospcie_wifi=24, vbt=)",
        "usb [again|phy]            the USB link's registers | detach and attach | with the PHY's reset (ZetaUsbLink.c)",
        "deadman <seconds>          return to the bootloader when USB is lost for that long (0 = off)",
        "sleep <ms>                 wait, for commands sent together",
        "cpu off|on <1..7>          power a core down or back up",
        "cpu sample <ms> [pid]      what every core runs, each millisecond, with the call stacks",
        "cpu count <ms> <user|all> <event>…  every core's hardware counters: cycles and up to six events (hexadecimal)",
        "trace <ms> <events> <filter> <file>  XNU's event recorder into a file, e.g. trace 1000 300000 C0x31,S0x140,C0xa0 /private/var/root/t.trace",
        "smp [1..7]                 start one queued core | counts",
        "on <n> <command>           run a command on core n | regs: this core's timer registers",
        "isa                        guest CPU identification registers (read-only; on <n> isa)",
        "power                     queue a short virtual power-key press (lock/wake)",
        "battery                   what the battery and USB give, what the phone uses",
        "date [seconds]            the time of day, in seconds since 1970",
        "bright [1..2047]          the panels' brightness",
        "touch <x> <y> [x2 y2 [ms]] a finger, 0..32767 across the two screens",
        "hz [60|90]                 how often the panels refresh",
        "wifi try <password>        compare the next join's key with an invented password's",
        "scan [on|off]              the display reads the GPU's picture itself, or gets a copy",
        "screen                     a picture of the screen, in the log (scripts/zeta-shell.py screen FILE.png)",
        "uptime | echo <text> | sync (files to storage) | reboot (to the bootloader)",
    };
    for (unsigned i = 0; i < sizeof lines / sizeof lines[0]; ++i) zeta_shell_line("%s", lines[i]);
}

static int run(char *text) {
    char *argv[8] = {0};
    int argc = 0;
    for (char *p = text; *p && argc < 8;) {
        while (*p == ' ') *p++ = 0;
        if (!*p) break;
        argv[argc++] = p;
        while (*p && *p != ' ') ++p;
    }
    if (!argc) return 0;
    const char *c = argv[0];
    int ok;
    if (!strcmp(c, "help")) {help(); return 0;}
    if (!strcmp(c, "echo")) {zeta_shell_line("%s", argc > 1 ? argv[1] : ""); return 0;}
    if (!strcmp(c, "uptime")) {
        zeta_shell_line("%llu s, received bytes dropped %llu, room 262144", mach_absolute_time() / 19200000ULL, &unixnu_dwc3_received_dropped ? unixnu_dwc3_received_dropped : 0ULL);
        return 0;
    }
    if (!strcmp(c,"power")) {
        const int status=zeta_hid_power_key?zeta_hid_power_key():-1;
        if(status){zeta_shell_line(status==-2?"power key already queued":"power-key HID service unavailable");return status==-2?EBUSY:ENODEV;}
        zeta_shell_line("short power-key press queued; release follows after 100 ms");return 0;
    }
    if (!strcmp(c, "pace")) {
        if (!zeta_pace_policy) return ENOTSUP;
        const unsigned was = zeta_pace_policy(argc < 2 ? -1 : !strcmp(argv[1], "load"));
        zeta_shell_line("in use the processors run %s%s; %s", was ? "by load" : "at their top", argc < 2 ? "" : " until now", zeta_pace_state());
        return 0;
    }
    if (!strcmp(c, "hz")) {
        if (!zeta_panel_hz) return ENOTSUP;
        const unsigned was = zeta_panel_hz(argc < 2 ? 0 : (unsigned)number(argv[1], &ok));
        zeta_shell_line("the panels refresh %u times a second%s", was, argc < 2 ? "" : " until the next picture");
        return 0;
    }
    if (!strcmp(c, "wifi")) {
        if (argc < 3 || strcmp(argv[1], "try")) return EINVAL;
        return zeta_wifi_try ? zeta_wifi_try(argv[2]) : ENOTSUP;
    }
    if (!strcmp(c, "scan")) {
        if (!zeta_scan) return ENOTSUP;
        uint64_t v[5];
        zeta_scan(argc < 2 ? -1 : !strcmp(argv[1], "on"), v);
        zeta_shell_line("the display reads the GPU's picture itself: %s; now %#llx, %llu pictures so, %llu copied, %llu errors", v[0] ? "on" : "off",
            v[1], v[2], v[3], v[4]);
        return 0;
    }
    if (!strcmp(c, "screen")) {if (!zeta_screen_picture) return ENOTSUP; zeta_screen_picture(); return 0;}
    if (!strcmp(c, "frames")) return zeta_frames_shell ? zeta_frames_shell(argc > 1 ? (unsigned)number(argv[1], &ok) : 60) : ENOTSUP;
    if (!strcmp(c, "gpu")) return zeta_gpu_shell ? zeta_gpu_shell(argc, argv) : ENOTSUP;
    if (!strcmp(c, "ps")) return ps();
    if (!strcmp(c, "touch") && argc == 3 && !strcmp(argv[1], "switch")) {   // the result goes to the log
        const unsigned rounds = (unsigned)number(argv[2], &ok);
        if (!zeta_touch_switch_test || !ok || !rounds || rounds > 1000) return EINVAL;
        zeta_touch_switch_test(rounds);
        return 0;
    }
    if (!strcmp(c, "touch") && (argc == 3 || argc >= 5)) {
        if (!native_touch_finger) return ENOTSUP;
        const int x = (int)number(argv[1], &ok), y = (int)number(argv[2], &ok);
        if (argc == 3) native_touch_finger(x, y, x, y, 80);
        else native_touch_finger(x, y, (int)number(argv[3], &ok), (int)number(argv[4], &ok), argc > 5 ? (unsigned)number(argv[5], &ok) : 300);
        return 0;
    }
    if (!strcmp(c, "kill") && argc >= 2) {
        const int pid = (int)number(argv[1], &ok);
        int ok2 = 1;
        const int signal = argc > 2 ? (int)number(argv[2], &ok2) : SIGTERM;
        if (!ok || !ok2 || pid <= 1) {zeta_shell_line("usage: kill <pid > 1> [signal]"); return EINVAL;}
        proc_signal(pid, signal);
        zeta_shell_line("signal %d -> %d", signal, pid);
        return 0;
    }
    if ((!strcmp(c, "ls") || !strcmp(c, "ll")) && argc >= 2) return list(argv[1], c[1] == 'l');
    if (!strcmp(c, "stat") && argc >= 2) {
        vfs_context_t context = vfs_context_create(NULL);
        const int error = file_stat(argv[1], context, 0);
        file_class(argv[1], context);
        vfs_context_rele(context);
        return error;
    }
    if ((!strcmp(c, "cat") || !strcmp(c, "hex") || !strcmp(c, "get")) && argc >= 2) {
        int ok1 = 1, ok2 = 1;
        const unsigned long long offset = argc > 2 ? number(argv[2], &ok1) : 0;
        const enum dump_kind kind = c[0] == 'c' ? kText : c[0] == 'h' ? kHex : kBase64;
        const unsigned long long length = argc > 3 ? number(argv[3], &ok2) : kind == kText ? 65536 : kind == kHex ? 4096 : ~0ULL;
        if (!ok1 || !ok2) {zeta_shell_line("usage: %s <path> [offset] [length]", c); return EINVAL;}
        return dump(argv[1], offset, length, kind);
    }
    if (!strcmp(c, "put") && argc >= 4) return put(argv[1], argv[2], argv[3]);
    if (!strcmp(c, "rm") && argc >= 2) return remove_file(argv[1]);
    if (!strcmp(c, "mkdir") && argc == 2) {
        const int error = native_owner_mkdir_gpu_path ? native_owner_mkdir_gpu_path(argv[1]) : ENOTSUP;
        zeta_shell_line("%s: mkdir %d", argv[1], error);
        return error;
    }
    if (!strcmp(c, "chown") && argc >= 4) return set_owner_or_mode(argv[1], argv[2], argv[3], 0);
    if (!strcmp(c, "chmod") && argc >= 3) return set_owner_or_mode(argv[1], argv[2], NULL, 1);
    if (!strcmp(c, "profile") && argc >= 2) return zeta_sandbox_profile(argv[1]) ? 0 : ENOENT;   // an iOS sandbox profile, until the next start
    if (!strcmp(c, "sysctl") && argc >= 2) return sysctl_command(argv[1], argc > 2 ? argv[2] : NULL);
    if ((!strcmp(c, "phys") || !strcmp(c, "mmio")) && argc >= 2) return memory(argv[1], argc > 2 ? argv[2] : NULL, c[0] == 'm');
    if (!strcmp(c, "mmiow") && argc >= 3) return mmio_write(argv[1], argv[2]);
    if (!strcmp(c, "poke") && argc >= 3) return poke(argv[1], argv[2]);
    if (!strcmp(c, "spmi") && argc >= 3) return spmi_read(argv[1], argv[2], argc > 3 ? argv[3] : NULL);
    if ((!strcmp(c, "ioreg") || !strcmp(c, "props")) && !zeta_shell_ioreg) {zeta_shell_line("ZetaShellIo.cpp was not built"); return ENOTSUP;}
    if (!strcmp(c, "ioreg")) {
        int ok2 = 1;
        const unsigned depth = argc > 2 ? (unsigned)number(argv[2], &ok2) : argc > 1 ? 2 : 3;
        return zeta_shell_ioreg(argc > 1 && strcmp(argv[1], "-") ? argv[1] : NULL, ok2 ? depth : 2);
    }
    if (!strcmp(c, "props") && argc >= 2) {
        int ok2 = 1;
        const unsigned index = argc > 2 ? (unsigned)number(argv[2], &ok2) : 0;
        return zeta_shell_props(argv[1], ok2 ? index : 0);
    }
    // An hvc from this kernel reset the phone at once (sh3-v1: hvc 0xc6006000, Gunyah hyp_identify); this OS reaches Gunyah through
    // smc vendor calls. "hvc!" still makes the call.
    if (!strcmp(c, "hvc")) {zeta_shell_line("hvc resets the Duo 2 (sh3-v1); use smc, or hvc! to call anyway"); return EPERM;}
    if ((!strcmp(c, "smc") || !strcmp(c, "hvc!")) && argc >= 2) return firmware_call(c[0] == 'h', argc, argv);
    if (!strcmp(c, "hw")) {
        if (!zeta_hardware_shell) {zeta_shell_line("hw: ZetaHardware is not in this kernel"); return ENOTSUP;}
        return zeta_hardware_shell(argc, argv);
    }
    if (!strcmp(c, "adsp")) {
        if (!zeta_adsp_shell) {zeta_shell_line("adsp: ZetaAdsp is not in this kernel"); return ENOTSUP;}
        return zeta_adsp_shell(argc, argv);
    }
    if (!strcmp(c, "usb") || !strcmp(c, "deadman")) {
        if (!zeta_usb_shell) {zeta_shell_line("ZetaUsbLink is not in this kernel"); return ENOTSUP;}
        return zeta_usb_shell(argc, argv);
    }
    if (!strcmp(c, "sleep") && argc >= 2) {IOSleep((unsigned)number(argv[1], &ok)); return 0;}
    if (!strcmp(c, "cpu") && argc >= 3 && !strcmp(argv[1], "sample")) {
        const unsigned ms = (unsigned)number(argv[2], &ok);
        const int pid = argc > 3 ? (int)number(argv[3], &ok) : -1;   // -1: every program, 0: the kernel's threads as well
        return ok ? zeta_cpu_sample(ms, pid, argc > 4 ? argv[4] : NULL) : EINVAL;
    }
    if (!strcmp(c, "trace") && (argc == 5 || argc == 6)) {
        const unsigned ms = (unsigned)number(argv[1], &ok), events = (unsigned)number(argv[2], &ok);
        return ok ? zeta_trace(ms, events, argv[3], argv[4], argc > 5 ? argv[5] : NULL) : EINVAL;
    }
    if (!strcmp(c, "cpu") && argc >= 3 && !strcmp(argv[1], "cache")) {
        const int core = (int)number(argv[2], &ok);
        const unsigned megabytes = argc > 3 ? (unsigned)number(argv[3], &ok) : 16;
        return ok ? zeta_cpu_cache(core, megabytes) : EINVAL;
    }
    if (!strcmp(c, "cpu") && argc >= 4 && argc <= 10 && !strcmp(argv[1], "count")) {
        uint32_t events[6] = {0};
        const unsigned ms = (unsigned)number(argv[2], &ok);
        int good = ok;
        for (int i = 4; i < argc; ++i) {
            char text[12];
            snprintf(text, sizeof text, "0x%s", argv[i]);
            events[i - 4] = (uint32_t)number(text, &ok);
            good = good && ok;
        }
        return good ? zeta_cpu_count(ms, !strcmp(argv[3], "user"), events, (unsigned)(argc - 4)) : EINVAL;
    }
    if (!strcmp(c, "cpu") && argc >= 3) return cpu_command(argv[1], argv[2]);
    if (!strcmp(c, "on") && argc >= 3) return on_cpu(argc, argv);
    if (!strcmp(c, "smp")) return smp_command(argc, argv);
    if (!strcmp(c, "battery")) {
        struct zeta_battery_state b;
        if (argc > 1) {  // battery packs: each pack's own gauge, with its block of telemetry
            for (unsigned i = 0; i < ZETA_BATTERY_PACKS; i++) {
                static struct zeta_battery_pack p;
                char hex[2 * 64 + 1];
                if (!zeta_battery_pack_last(i, &p)) {zeta_shell_line("pack %u: no report", i); continue;}
                zeta_shell_line("pack %u: current %d, voltage %d, remaining %d, full %d, percent %d, temperature %d, status %d, design %d, present %d, cycles %d (good %#x)", i,
                    p.values[0], p.values[1], p.values[2], p.values[3], p.values[4], p.values[5], p.values[6], p.values[7], p.values[8], p.values[9], p.good);
                for (unsigned at = 0; at < p.block_size && at < sizeof(p.block); at += 64) {
                    unsigned n = 0;
                    for (; n < 64 && at + n < p.block_size && at + n < sizeof(p.block); n++) snprintf(hex + 2 * n, 3, "%02x", p.block[at + n]);
                    zeta_shell_line("pack %u +%u %s", i, at, hex);
                }
            }
            return 0;
        }
        if (!zeta_battery_last(&b)) {zeta_shell_line("battery: no report yet"); return EAGAIN;}
        // The current is positive while the battery is charged (at 100 % it is 0): what the phone uses is what USB gives without that.
        const long long own = (long long)b.voltage_uv / 1000 * (b.current_ua / 1000) / 1000, usb = (long long)b.usb_voltage_uv / 1000 * (b.usb_current_ua / 1000) / 1000;
        zeta_shell_line("battery %d mV %d mA, usb %d mV %d mA, %d.%02d C, %d.%02d %%, used %lld mW", b.voltage_uv / 1000, b.current_ua / 1000, b.usb_voltage_uv / 1000, b.usb_current_ua / 1000,
            b.temperature_hundredths / 100, b.temperature_hundredths % 100, b.percent_hundredths / 100, b.percent_hundredths % 100, usb - own);
        return 0;
    }
    if (!strcmp(c, "date")) {
        const int64_t set = argc > 1 ? (int64_t)number(argv[1], &ok) : 0;
        zeta_shell_line("%lld s since 1970", (long long)zeta_clock(ok ? set : 0));
        return 0;
    }
    if (!strcmp(c, "bright")) {
        const unsigned level = argc > 1 ? (unsigned)number(argv[1], &ok) : 0;
        if (argc > 1 && ok) zeta_panel_brightness(level);
        zeta_shell_line("panels at %u of 2047", argc > 1 ? level : zeta_panel_brightness_now());
        return 0;
    }
    if (!strcmp(c, "regs")) return regs();
    if (!strcmp(c, "isa")) return isa();
    if (!strcmp(c, "sync")) {sync_internal(); return 0;}
    if (!strcmp(c, "reboot")) {zeta_shell_line("returning to the bootloader"); sync_internal(); IOSleep(200); reboot_to_bootloader(); return EIO;}
    zeta_shell_line("unknown command or missing arguments: %s (try help)", c);
    return EINVAL;
}

static void shell_thread(void *parameter, wait_result_t result) {
    (void)parameter;
    (void)result;
    static char line[4096];
    unsigned length = 0;
    int overflow = 0;
    printf("zeta-shell: ready (scripts/zeta-shell.py)\n");
    for (;;) {
        uint8_t chunk[256];
        const unsigned count = unixnu_dwc3_read(chunk, sizeof chunk);
        if (!count) {IOSleep(2); continue;}
        for (unsigned i = 0; i < count; ++i) {
            const char c = (char)chunk[i];
            if (c == '\r' || c == 0) continue;
            if (c != '\n') {
                if (length < sizeof line - 1) line[length++] = c;
                else overflow = 1;
                continue;
            }
            line[length] = 0;
            // "\0ZETA:..." console frames end up here too; they are the console's, not the shell's.
            char *text = line;
            reply_id = 0;
            if (*text >= '0' && *text <= '9') {
                while (*text >= '0' && *text <= '9') reply_id = reply_id * 10 + (unsigned)(*text++ - '0');
                while (*text == ' ') ++text;
            }
            // Empty lines (the host sends one first to end any partial line) and console frames get no reply.
            if (!strncmp(line, "ZETA:", 5) || (!reply_id && !*text)) {length = 0; overflow = 0; continue;}
            int status;
            if (overflow) {zeta_shell_line("line longer than %zu bytes", sizeof line - 1); status = E2BIG;}
            else status = run(text);
            wait_for_room();
            printf("@z%u.%d\n", reply_id, status);
            length = 0;
            overflow = 0;
        }
    }
}

// zeta-wdog-pet=<ms>: pet the APSS watchdog (0x17c10000, WDT0_RST = 1 at +0x4) every <ms> as stock qcom_soc_wdt.c does,
// writes only. SMP boots reset about 300 s after launchd started while one core idling alone lives on: a watchdog the
// bootloader armed and that counts only while the APSS is awake would do that.
static void wdog_pet_thread(void *parameter, wait_result_t result) {
    (void)result;
    const unsigned period = (unsigned)(uintptr_t)parameter;
    struct io_window window;
    volatile uint32_t *const wdt = io_open(&window, 0x17c10000, 0x20);
    if (!wdt) {printf("zeta-wdog: map failed\n"); return;}
    printf("zeta-wdog: petting WDT0_RST every %u ms\n", period);
    for (unsigned n = 0;; ++n) {
        wdt[1] = 1;
        __asm__ volatile("dsb sy" ::: "memory");
        if (n < 3 || n % 600 == 0) printf("zeta-wdog: pet %u\n", n);
        IOSleep(period);
    }
}

void zeta_shell_start(void) {
    zeta_watchdog_start();
    zeta_llcc_start(); zeta_panic_start();
    (void)ZetaSmcStart();
    (void)ZetaBatteryStart();  // before the programs that ask for it once; its values come with the first reading
    (void)ZetaBacklightStart();
    if (zeta_usb_link_start) zeta_usb_link_start(); // before the DSP, which takes the USB-C port over
    if (zeta_hardware_start) zeta_hardware_start(); // ADSP/battery and Wi-Fi by boot-arg, once the Data volume is up
    unsigned pet = 0;
    if (PE_parse_boot_argn("zeta-wdog-pet", &pet, sizeof pet) && pet) {
        thread_t petter = THREAD_NULL;
        if (kernel_thread_start(wdog_pet_thread, (void *)(uintptr_t)pet, &petter) == KERN_SUCCESS) thread_deallocate(petter);
    }
    unsigned enabled = 1;
    PE_parse_boot_argn("zeta-shell", &enabled, sizeof enabled);
    if (!enabled || !unixnu_dwc3_read) return;
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(shell_thread, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
