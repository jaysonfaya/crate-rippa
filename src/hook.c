/* From JF VIZ 1.5.0 (JJ DA PLUG), used by CRATE RIPPA for its TV. Redirect a function imported by the other libraries of this process (MPC and its libraries) by
 * rewriting their GOT entries. Used for ioctl (to stay in step with MPC's own screen commits) and snd_rawmidi_read (to see
 * the hardware pads). Fails closed: if no entry is found nothing changes. Our own library is skipped. */
#define _GNU_SOURCE
#include "hook.h"
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__arm__)
#define R_GLOB 21
#define R_JUMP 22
#define R_ABS 2
#elif defined(__aarch64__)
#define R_GLOB 1025
#define R_JUMP 1026
#define R_ABS 257
#elif defined(__x86_64__)
#define R_GLOB 6
#define R_JUMP 7
#define R_ABS 1
#else
#define R_GLOB -1
#define R_JUMP -1
#define R_ABS -1
#endif

#if __SIZEOF_POINTER__ == 8
#define RTYPE(i) ELF64_R_TYPE(i)
#define RSYM(i) ELF64_R_SYM(i)
#else
#define RTYPE(i) ELF32_R_TYPE(i)
#define RSYM(i) ELF32_R_SYM(i)
#endif

typedef struct { const char *name; void *repl; void **orig; int patched; uintptr_t self_lo, self_hi; uintptr_t relro_lo, relro_hi; } job_t;

static int patch_slot(void **slot, void *repl, void **orig, int relro) {
    long pg = sysconf(_SC_PAGESIZE);
    uintptr_t a = (uintptr_t)slot & ~(uintptr_t)(pg - 1);
    if (*slot == repl) return 1;
    if (mprotect((void *)a, pg, PROT_READ | PROT_WRITE)) return 0;
    if (!*orig) *orig = *slot;
    if (*slot != *orig && *slot != repl) {
        /* another plugin (THE PUBLISHER's preview) already hooked this slot: chain to its hook, so both keep working */
        *orig = *slot;
    }
    *slot = repl;
    if (relro) mprotect((void *)a, pg, PROT_READ);   /* only RELRO pages were read-only before */
    return 1;
}

static void scan_rel(job_t *j, ElfW(Addr) base, const void *rel, size_t sz, int rela, const ElfW(Sym) *sym, const char *str) {
    size_t ent = rela ? sizeof(ElfW(Rela)) : sizeof(ElfW(Rel));
    for (size_t o = 0; o + ent <= sz; o += ent) {
        ElfW(Addr) off; uintptr_t info;
        if (rela) { const ElfW(Rela) *r = (const ElfW(Rela) *)((const char *)rel + o); off = r->r_offset; info = r->r_info; }
        else { const ElfW(Rel) *r = (const ElfW(Rel) *)((const char *)rel + o); off = r->r_offset; info = r->r_info; }
        int t = (int)RTYPE(info);
        if (t != R_GLOB && t != R_JUMP && t != R_ABS) continue;
        unsigned si = (unsigned)RSYM(info);
        if (!si) continue;
        const char *nm = str + sym[si].st_name;
        if (strcmp(nm, j->name)) continue;
        uintptr_t sa = (uintptr_t)(base + off);
        if (patch_slot((void **)sa, j->repl, j->orig, sa >= j->relro_lo && sa < j->relro_hi)) j->patched++;
    }
}

static int cb(struct dl_phdr_info *info, size_t size, void *data) {
    job_t *j = data;
    (void)size;
    for (int i = 0; i < info->dlpi_phnum; i++) {   /* ourselves: the module whose loaded code holds hook_install */
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        uintptr_t lo = info->dlpi_addr + ph->p_vaddr;
        if (ph->p_type == PT_LOAD && j->self_lo >= lo && j->self_lo < lo + ph->p_memsz) return 0;
    }
    const char *n = info->dlpi_name ? info->dlpi_name : "";
    if (strstr(n, "/libc.so") || strstr(n, "/libc-") || strstr(n, "ld-linux") || strstr(n, "linux-vdso") || strstr(n, "/libdl")) return 0;
    /* another JJ DA PLUG screen layer (JF VIZ, THE PUBLISHER, CRATE RIPPA) keeps its own calls: it is not MPC */
    if (strstr(n, "jfviz.so") || strstr(n, "jj_publisher.so") || strstr(n, "jj_craterippa")) return 0;
    j->relro_lo = j->relro_hi = 0;
    for (int i = 0; i < info->dlpi_phnum; i++)
        if (info->dlpi_phdr[i].p_type == PT_GNU_RELRO) {
            j->relro_lo = info->dlpi_addr + info->dlpi_phdr[i].p_vaddr;
            j->relro_hi = j->relro_lo + info->dlpi_phdr[i].p_memsz;
        }
    for (int i = 0; i < info->dlpi_phnum; i++) {
        if (info->dlpi_phdr[i].p_type != PT_DYNAMIC) continue;
        const ElfW(Dyn) *d = (const ElfW(Dyn) *)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
        const ElfW(Sym) *sym = NULL; const char *str = NULL;
        const void *rel = NULL, *rela = NULL, *jmp = NULL; size_t relsz = 0, relasz = 0, jmpsz = 0; long pltrel = 0;
        for (; d->d_tag != DT_NULL; d++) {
            switch (d->d_tag) {
            case DT_SYMTAB: sym = (const ElfW(Sym) *)d->d_un.d_ptr; break;
            case DT_STRTAB: str = (const char *)d->d_un.d_ptr; break;
            case DT_REL: rel = (const void *)d->d_un.d_ptr; break;
            case DT_RELSZ: relsz = d->d_un.d_val; break;
            case DT_RELA: rela = (const void *)d->d_un.d_ptr; break;
            case DT_RELASZ: relasz = d->d_un.d_val; break;
            case DT_JMPREL: jmp = (const void *)d->d_un.d_ptr; break;
            case DT_PLTRELSZ: jmpsz = d->d_un.d_val; break;
            case DT_PLTREL: pltrel = (long)d->d_un.d_val; break;
            }
        }
        if (!sym || !str) continue;
        /* glibc relocates these d_ptr values already for most objects; if one still looks relative, add the base */
        ElfW(Addr) b = info->dlpi_addr;
#define FIX(p) do { if (p && (ElfW(Addr))(p) < b) p = (const void *)((ElfW(Addr))(p) + b); } while (0)
        FIX(rel); FIX(rela); FIX(jmp);
        if ((ElfW(Addr))sym < b) sym = (const ElfW(Sym) *)((ElfW(Addr))sym + b);
        if ((ElfW(Addr))str < b) str = str + b;
        if (rel) scan_rel(j, b, rel, relsz, 0, sym, str);
        if (rela) scan_rel(j, b, rela, relasz, 1, sym, str);
        if (jmp) scan_rel(j, b, jmp, jmpsz, pltrel == DT_RELA, sym, str);
    }
    return 0;
}

int hook_install(const char *name, void *repl, void **orig) {
    if (R_JUMP < 0) return 0;
    Dl_info di;
    job_t j = { name, repl, orig, 0, 0, 0 };
    (void)di;
    j.self_lo = (uintptr_t)(void *)hook_install;   /* works for a PIE, a non-PIE and a shared library alike */
    if (!*orig) *orig = dlsym(RTLD_DEFAULT, name);
    if (!*orig) return 0;
    dl_iterate_phdr(cb, &j);
    return j.patched;
}

void hook_pin_self(void) {   /* never unload: a thread of MPC may be inside one of our hooks */
    Dl_info di;
    if (dladdr((void *)hook_pin_self, &di) && di.dli_fname) dlopen(di.dli_fname, RTLD_NOW | RTLD_NODELETE | RTLD_NOLOAD);
}
