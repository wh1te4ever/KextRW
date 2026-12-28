#include "../lib/libkextrw.h"
#include "pte.h"
#include "kextrw_test.h"

#include <mach-o/loader.h>
#include <mach/arm/vm_param.h>
#include <mach/mach_init.h>
#include <mach/thread_act.h>
#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/errno.h>

// The following offsets are specific to MacBook Air M5 (Mac17,3) running macOS 27.2.1 (26A5353q)

/*
Note: I have experienced some issues with calling some pmap functions (e.g. `pmap_enter_options_addr`), where my Mac seemingly panics, but there is no panic log once it powers back on. I have no idea what causes this, it could be something to do with SPTM.
*/

struct tt_level arm_tt_level[4] = {
    [0] = (struct tt_level){
		.offMask = ARM_16K_TT_L0_OFFMASK,
		.shift = ARM_16K_TT_L0_SHIFT,
		.indexMask = ARM_16K_TT_L0_INDEX_MASK,
		.validMask = ARM_TTE_VALID,
		.typeMask = ARM_TTE_TYPE_MASK,
		.typeBlock = ARM_TTE_TYPE_BLOCK,
	},
	[1] = (struct tt_level){
		.offMask = ARM_16K_TT_L1_OFFMASK,
		.shift = ARM_16K_TT_L1_SHIFT,
		.indexMask = ARM_16K_TT_L1_INDEX_MASK_T8142, // kconstant(ARM_TT_L1_INDEX_MASK),
		.validMask = ARM_TTE_VALID,
		.typeMask = ARM_TTE_TYPE_MASK,
		.typeBlock = ARM_TTE_TYPE_BLOCK,
	},
	[2] = (struct tt_level){
		.offMask = ARM_16K_TT_L2_OFFMASK,
		.shift = ARM_16K_TT_L2_SHIFT,
		.indexMask = ARM_16K_TT_L2_INDEX_MASK,
		.validMask = ARM_TTE_VALID,
		.typeMask = ARM_TTE_TYPE_MASK,
		.typeBlock = ARM_TTE_TYPE_BLOCK,
	},
	[3] = (struct tt_level){
		.offMask = ARM_16K_TT_L3_OFFMASK,
		.shift = ARM_16K_TT_L3_SHIFT,
		.indexMask = ARM_16K_TT_L3_INDEX_MASK,
		.validMask = ARM_TTE_VALID,
		.typeMask = ARM_TTE_TYPE_MASK,
		.typeBlock = ARM_TTE_TYPE_L3BLOCK,
	},
};

// Kernel functions
#define PHYSTOKV                kslide(0xFFFFFE000BED8268)
#define PANIC                   kslide(0xFFFFFE000C695510)
#define KALLOC_EXTERNAL         kslide(0xFFFFFE000BD53B10)
#define KFREE_EXTERNAL          kslide(0xFFFFFE000BD54134)
#define COPYIN_MTE_LOAD_TAG		kslide(0xFFFFFE000BCBDEBC)	// ref: __copyin_mte_load_tag

// Kernel constants and variables
#define KERNPROC                kslide(0xFFFFFE0007FA5738)
#define cpuTTEP                 kslide(0xFFFFFE0007E84DE8)
#define libsptm_papt_ranges     kslide(0xFFFFFE0007FA5C10)
#define libsptm_n_papt_ranges   kslide(0xFFFFFE0007FA5C08)
#define gDramBase				kslide(0xFFFFFE0007E84CF0)
#define mte_tag_storage_start	kslide(0xFFFFFE0007E84288)

// Kernel structure sizes
#define size_ipc_entry (0x18)               // (lldb) p/x sizeof(ipc_entry)

// KWRITE GADGET: `BTI c; STR X1, [X0]; RET` (opcode: 5F 24 03 D5 01 00 00 F9 C0 03 5F D6)
#define BTI_STR_X1_X0_RET           kslide(0xFFFFFE00093F0380)

#define ksizeof(type) size_##type

// Kernel structure offsets
#define off_proc_pid                (0x60)  // (lldb) p/x offsetof(proc, p_pid)
#define off_proc_next               (0x0)   // (lldb) p/x offsetof(proc, p_list.le_next)
#define off_proc_prev               (0x8)   // (lldb) p/x offsetof(proc, p_list.le_prev)
#define off_proc_p_proc_ro          (0x18)  // (lldb) p/x offsetof(proc, p_proc_ro)
#define off_proc_ro_pr_task         (0x8)   // (lldb) p/x offsetof(proc_ro, pr_task)
#define off_task_map                (0x28)  // (lldb) p/x offsetof(task, map)
#define off_vm_map_pmap             (0x58)  // (lldb) p/x offsetof(_vm_map, pmap)
#define off_ipc_space_table         (0x48)  // (lldb) p/x offsetof(ipc_space, is_table)
#define off_task_itk_space          (0x318) // (lldb) p/x offsetof(task, itk_space)
#define off_ipc_entry_object        (0x0)   // (lldb) p/x offsetof(ipc_entry, ie_object)
#define off_ipc_port_kobject        (0x50)  // (lldb) p/x offsetof(ipc_port, ip_kobject)

#define koffsetof(type, field) off_##type##_##field

void panic(const char *msg, ...)
{
    char *panicMessage = NULL;
    va_list args;
    va_start(args, msg);
    vasprintf(&panicMessage, msg, args);
    va_end(args);
    uint64_t panicMsgBuf = kalloc(strlen(panicMessage) + 1);
    kwritebuf(panicMsgBuf, (void *)panicMessage, strlen(panicMessage) + 1);
    kcall(PANIC, (uint64_t []){ panicMsgBuf }, 1);
    kfree(panicMsgBuf, strlen(panicMessage) + 1);
}

static uint64_t kernproc = 0;

static uint64_t proc_find(pid_t pid)
{
    if (!kernproc) return 0;
    uint64_t curProc = kernproc;
    while (curProc > gKernelBase) {
        pid_t curPid = kread32(curProc + koffsetof(proc, pid));
        if (curPid == pid) break;
        curProc = kread64(curProc + koffsetof(proc, prev));
    }
    return curProc;
}

static uint64_t proc_task(uint64_t proc)
{
    uint64_t p_proc_ro = kread64(proc + off_proc_p_proc_ro);
    uint64_t pr_task = kread64(p_proc_ro + off_proc_ro_pr_task);
    return pr_task;
}

static uint64_t task_map(uint64_t task)
{
    return kreadptr(task + koffsetof(task, map));
}

static uint64_t task_pmap(uint64_t task)
{
    return kreadptr(task_map(task) + koffsetof(vm_map, pmap));
}

static uint64_t ipc_entry_lookup(uint64_t task, mach_port_t port)
{
    uint64_t itk_space = kreadptr(task + koffsetof(task, itk_space));
    uint64_t is_table = kread_smrptr(itk_space + koffsetof(ipc_space, table));
    uint64_t ipc_entry = (is_table + (ksizeof(ipc_entry) * (port >> 8)));
    return ipc_entry;
}

static uint64_t task_get_ipc_port_kobject(uint64_t task, mach_port_t port)
{
    uint64_t ipc_entry = ipc_entry_lookup(task, port);
    uint64_t object = kreadptr(ipc_entry + koffsetof(ipc_entry, object));
    uint64_t kobject = kreadptr(object + koffsetof(ipc_port, kobject));
    return kobject;
}

void kcall_kwrite64(uint64_t where, uint64_t what) {
    kcall(BTI_STR_X1_X0_RET, (uint64_t []){ where, what,  }, 2);
}

uint64_t sptm_phystokv(uint64_t pa)
{
	uint64_t papt_table = kread64(libsptm_papt_ranges);
	uint64_t papt_table_n = kread32(kread64(libsptm_n_papt_ranges));

	struct sptm_papt_entry {
		uint64_t paddr_start;
		uint64_t papt_start;
		uint64_t num_mappings;
	} sptm_papt_table[papt_table_n];

	kreadbuf(papt_table, &sptm_papt_table[0], sizeof(sptm_papt_table));

	for (uint64_t i = 0; i < papt_table_n; i++) {
		struct sptm_papt_entry *curEntry = &sptm_papt_table[i];

		uint64_t len = curEntry->num_mappings * vm_kernel_page_size;
		if ((pa >= curEntry->paddr_start) && (pa < (curEntry->paddr_start + len))) {
			return pa - curEntry->paddr_start + curEntry->papt_start;
		}
	}

	return 0;
}

uint64_t vtophys_lvl(uint64_t tte_ttep, uint64_t va, uint64_t *leaf_level, uint64_t *leaf_tte_ttep)
{
	errno = 0;
	const uint64_t ROOT_LEVEL = PMAP_TT_L1_LEVEL;
	const uint64_t LEAF_LEVEL = *leaf_level;

	uint64_t pa = 0;

	bool physical = !(bool)(tte_ttep & 0xf000000000000000);

	for (uint64_t curLevel = ROOT_LEVEL; curLevel <= LEAF_LEVEL; curLevel++) {
		if (curLevel > PMAP_TT_L3_LEVEL) {
			errno = 1041;
			return 0;
		}

		struct tt_level *lvlp = &arm_tt_level[curLevel];
		uint64_t tteIndex = (va & lvlp->indexMask) >> lvlp->shift;
		uint64_t tteEntry = 0;
		if (physical) {
			uint64_t tte_pa = tte_ttep + (tteIndex * sizeof(uint64_t));
			uint64_t tte_va = sptm_phystokv(tte_pa);
			if (!tte_va) {
				printf("WARNING: phystokv(0x%llX) -> 0, page is not in the PAPT\n", tte_pa);
				errno = 1044;
				return 0;
			}
			tteEntry = kread64(tte_va);
			if (leaf_tte_ttep) *leaf_tte_ttep = tte_pa;
			if (leaf_level) *leaf_level = curLevel;
		}
		else if (/* gPrimitives.kreadbuf && */ !physical) {
			uint64_t tte_va = tte_ttep + (tteIndex * sizeof(uint64_t));
			tteEntry = kread64(tte_va);
			if (leaf_tte_ttep) *leaf_tte_ttep = tte_va;
			if (leaf_level) *leaf_level = curLevel;
		}
		else {
			printf("WARNING: Failed %s translation, no function to do it.\n", physical ? "physical" : "virtual");
			errno = 1043;
			return 0;
		}

		if ((tteEntry & lvlp->validMask) != lvlp->validMask) {
			errno = 1042;
			return 0;
		}

		if ((tteEntry & lvlp->typeMask) == lvlp->typeBlock) {
			// Found block mapping, no matter what level we are in, this is the end
			return ((tteEntry & ARM_TTE_PA_MASK & ~lvlp->offMask) | (va & lvlp->offMask));
		}

		if (physical) {
			tte_ttep = tteEntry & ARM_TTE_TABLE_MASK;
		}
		else {
			tte_ttep = sptm_phystokv(tteEntry & ARM_TTE_TABLE_MASK);
			if (!tte_ttep) {
				printf("WARNING: phystokv(0x%llX) -> 0, page is not in the PAPT\n", tteEntry & ARM_TTE_TABLE_MASK);
				errno = 1044;
				return 0;
			}
		}
	}

	// If we end up here, it means we did not find a block mapping
	// In this case, return the last page table address we traversed
	return tte_ttep;
}

uint64_t vtophys(uint64_t tte_ttep, uint64_t va)
{
	uint64_t level = PMAP_TT_L3_LEVEL;
	return vtophys_lvl(tte_ttep, va, &level, NULL);
}

uint64_t kvtophys_alt(uint64_t va)
{
	return vtophys(kread64(cpuTTEP), va);
}





#define VM_MEMTAG_PTR_SIZE         56
#define VM_MEMTAG_TAG_SIZE          4
#define VM_MEMTAG_UPPER_SIZE        4

typedef uint8_t vm_memtag_t;

union vm_memtag_ptr {
	long value;

	struct {
		long ptr_bits:                  VM_MEMTAG_PTR_SIZE;
		vm_memtag_t ptr_tag:            VM_MEMTAG_TAG_SIZE;
		long ptr_upper:                 VM_MEMTAG_UPPER_SIZE;
	};
};

static inline vm_map_address_t
vm_memtag_insert_tag(vm_map_address_t naked_ptr, vm_memtag_t tag)
{
	union vm_memtag_ptr p = {
		.value = (long)naked_ptr,
	};

	p.ptr_tag = tag;
	return (vm_map_address_t)p.value;
}

static inline vm_memtag_t
vm_memtag_extract_tag(vm_map_address_t tagged_ptr)
{
	union vm_memtag_ptr p = {
		.value = (long)tagged_ptr,
	};

	return p.ptr_tag;
}

uint64_t mte_load_tag(uint64_t addr) { 
	uint64_t pa = kvtophys_alt(addr);
	if(!pa)	return 0;
	
	uint64_t kptr = kalloc(8);
	if(!kptr)	return 0;

	kcall(COPYIN_MTE_LOAD_TAG, (uint64_t[]){addr, kptr}, 2);

	uint64_t tagged = kread64(kptr);
	kfree(kptr, 8);

	return vm_memtag_insert_tag(addr, vm_memtag_extract_tag(tagged));
}

int main(void) {
    if (kextrw_init() == -1) {
        printf("Failed to initialize KextRW\n");
        return 1;
    }

    uint64_t kernelBase = get_kernel_base();

    printf("Kernel base (VA): 0x%llX\n", kernelBase);
    printf("Kernel base (PA): 0x%llX\n", kvtophys(kernelBase));
    printf("Kernel slide: 0x%llX\n", kslide(0));

    printf("kread32(0x%llX) -> 0x%X\n", kernelBase, kread32(kernelBase));

    uint64_t alloc = kalloc(0x100);
    printf("kalloc(0x100) -> 0x%llX\n", alloc);
    printf("kread64(0x%llX) -> 0x%llX\n", alloc, kread64(alloc));
    kcall_kwrite64(alloc, 0x4142434445464748);
    printf("Wrote 0x4142434445464748 to 0x%llX\n", alloc);
    printf("kread64(0x%llX) -> 0x%llX\n", alloc, kread64(alloc));
    kfree(alloc, 0x100);

    uint64_t kbasePA = kvtophys(kernelBase);
    printf("kvtophys(0x%llX) -> 0x%llX\n", kernelBase, kbasePA);
	kbasePA = kvtophys_alt(kernelBase);
	printf("kvtophys_alt(0x%llX) -> 0x%llX\n", kernelBase, kbasePA);

    printf("physread32(0x%llX) -> 0x%X\n", kbasePA, physread32(kbasePA));
    printf("phystokv(0x%llX) -> 0x%llX\n", kbasePA, kcall(PHYSTOKV, (uint64_t []){ kbasePA}, 1));

    kernproc = kread64(KERNPROC);
    uint64_t kernel_task = proc_task(kernproc);

    uint64_t self_proc = proc_find(getpid());
    uint64_t self_task = proc_task(self_proc);
    uint64_t self_vm_map = task_map(self_task);
    uint64_t self_pmap = task_pmap(self_task);
	uint64_t self_pmap_no_mte_tag = xpaci(self_pmap);

    printf("kernproc: 0x%llX\n", kernproc);
    printf("kernel_task: 0x%llX\n", kernel_task);
    printf("Our proc: 0x%llX\n", self_proc);
    printf("Our task: 0x%llX\n", self_task);
    printf("Our vm_map: 0x%llX\n", self_vm_map);
    printf("Our pmap: 0x%llX\n", self_pmap);
	printf("Our pmap, but no mte tag: 0x%llX\n", self_pmap_no_mte_tag);
	printf("mte_load_tag(0x%llX) -> 0x%llX\n", self_pmap_no_mte_tag, mte_load_tag(self_pmap_no_mte_tag));

    uint64_t called_kalloc = kcall(KALLOC_EXTERNAL, (uint64_t []){ 0x100 }, 1);
    printf("kcall: kalloc_external(0x100) -> 0x%llX\n", called_kalloc);
    if (called_kalloc) {
        kcall(KFREE_EXTERNAL, (uint64_t []){ called_kalloc, 0x100 }, 2);
    }

    uint64_t kobject = task_get_ipc_port_kobject(self_task, mach_task_self());
    printf("mach_task_self() kobject: 0x%llX\n", kobject);

    kextrw_deinit();
    return 0;
}