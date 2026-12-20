/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: Copyright (C) 2026 Riversoft Studios */

#include "LineExecutable.h"
#include "LineMemory.h"
#include "LineRenderer.h"
#include "LineFilesystem.h"
#include "printf.h"
#include "LineExecutableLoader.h"

#ifdef CONFIG_ELF

/* TODO: The reason this is a TEST stack size is because currently, ELF loading is still in TESTing. */
#define ELF_TEST_STACK_SIZE (16 * 1024)

static int elf_read_exact(int fileno, void* buf, size_t len)
{
	uint8_t* dst = (uint8_t *) buf;
	size_t total = 0;

	while (total < len) {
		ptrdiff_t n = read_fileno(fileno, dst + total, len - total);

		if (n <= 0)
			return -1;
		total += (size_t)n;
	}
	return 0;
}

static void* elf_vaddr_to_ptr(uintptr_t load_bias, uintptr_t min_vaddr, uintptr_t max_vaddr,
	Elf_Addr vaddr, size_t access_size)
{
	uintptr_t addr = (uintptr_t) vaddr;

	if (addr < min_vaddr || addr > max_vaddr || access_size > max_vaddr - addr)
		return NULL;
	return (void *)(load_bias + addr);
}

static int elf_validate_header(const Elf_Ehdr* ehdr)
{
	uint8_t expected_class = (CPU_BITS == 32) ? ELFCLASS32 : ELFCLASS64;

	if (!valid_elf_magic(*ehdr)) {
		terminal_writestring("Invalid ELF magic.\n");
		return -1;
	}

	if (ehdr->e_ident[EI_CLASS] != expected_class || ehdr->e_ident[EI_DATA] != ELFDATA2LSB
		|| ehdr->e_ident[EI_VERSION] != EV_CURRENT || ehdr->e_version != EV_CURRENT) {
		terminal_writestring("Unsupported ELF class, endianness, or version.\n");
		return -1;
	}
#ifdef ARCH_i386
	if (ehdr->e_machine != EM_386) {
		terminal_writestring("ELF machine is not i386.\n");
		return -1;
	}
#elif defined(ARCH_x86_64)
	if (ehdr->e_machine != EM_X86_64) {
		terminal_writestring("ELF machine is not x86_64.\n");
		return -1;
	}
#elif defined(ARCH_riscv64)
	if (ehdr->e_machine != EM_RISCV) {
		terminal_writestring("ELF machine is not RISC-V.\n");
		return -1;
	}
#else
#error "Unsupported architecture."
#endif

	if (!is_elf_pie(*ehdr)) {
		terminal_writestring("ELF is not PIE.\n");
		return -1;
	}

	if (ehdr->e_phoff == 0 || ehdr->e_phnum == 0 || ehdr->e_phentsize != sizeof(Elf_Phdr)) {
		terminal_writestring("Invalid ELF program header table.\n");
		return -1;
	}

	return 0;
}

/** Resolve a symbol index in DT_SYMTAB to its relocated runtime address.
 ** @retval 0 Success (writing *out_addr)
 ** @retval -1 Undefined/missing */
static int elf_resolve_symbol(const uint8_t* symtab, size_t syment, uintptr_t load_bias,
	uint32_t sym_idx, uintptr_t* out_addr)
{
	if (!symtab || sym_idx == 0)
		return -1;

	const Elf_Sym* sym = (const Elf_Sym *)(symtab + (size_t)sym_idx * syment);

	/* Standalone PIEs cannot resolve undefined external symbols (we are static linking all of
	   LineCore). */
	if (sym->st_shndx == SHN_UNDEF)
		return -1;

	*out_addr = load_bias + (uintptr_t) sym->st_value;
	return 0;
}

/* The reason we have these functions is because of how CPUs work. I recommend you ask a smarter person about this and not me. */
static int elf_apply_rel_table(const uint8_t* table, size_t total_bytes, size_t ent_size,
	uintptr_t load_bias, uintptr_t min_vaddr, uintptr_t max_vaddr, const uint8_t* symtab,
	size_t syment, size_t* applied_count)
{
	if (ent_size < sizeof(Elf_Rel))
		return -1;

	for (size_t off = 0; off + ent_size <= total_bytes; off += ent_size) {
		const Elf_Rel* rel = (const Elf_Rel *)(table + off);
		uint32_t r_type = (uint32_t) ELF_R_TYPE(rel->r_info);
		uint32_t r_sym = (uint32_t) ELF_R_SYM(rel->r_info);
		void* target =
			elf_vaddr_to_ptr(load_bias, min_vaddr, max_vaddr, rel->r_offset, sizeof(uintptr_t));

		if (!target) {
			printf("Relocation offset 0x%lx out of bounds.\n", (unsigned long)rel->r_offset);
			return -1;
		}
#ifdef ARCH_i386
		uint32_t* slot32 = (uint32_t *) target;
		uintptr_t sym_addr = 0;

		switch (r_type) {
		case R_386_NONE:
			break;
		case R_386_RELATIVE:
			*slot32 += (uint32_t) load_bias;
			(*applied_count)++;
			break;
		case R_386_32:
			if (elf_resolve_symbol(symtab, syment, load_bias, r_sym, &sym_addr) != 0)
				return -1;
			*slot32 += (uint32_t) sym_addr;
			(*applied_count)++;
			break;
		case R_386_PC32:
			if (elf_resolve_symbol(symtab, syment, load_bias, r_sym, &sym_addr) != 0)
				return -1;
			*slot32 += (uint32_t) (sym_addr - (uintptr_t) slot32);
			(*applied_count)++;
			break;
		case R_386_GLOB_DAT:
		case R_386_JMP_SLOT:
			if (elf_resolve_symbol(symtab, syment, load_bias, r_sym, &sym_addr) != 0)
				return -1;
			*slot32 = (uint32_t) sym_addr;
			(*applied_count)++;
			break;
		default:
			printf("Unsupported DT_REL type %u.\n", (unsigned int)r_type);
			return -1;
		}
#else
		(void)r_sym;
		(void)symtab;
		(void)syment;
		if (r_type != 0) {
			printf("Unsupported DT_REL type %u on this arch.\n", (unsigned int)r_type);
			return -1;
		}
#endif
	}
	return 0;
}

static int elf_apply_rela_table(const uint8_t* table, size_t total_bytes, size_t ent_size,
	uintptr_t load_bias, uintptr_t min_vaddr, uintptr_t max_vaddr, const uint8_t* symtab,
	size_t syment, size_t* applied_count)
{
	if (ent_size < sizeof(Elf_Rela))
		return -1;

	for (size_t off = 0; off + ent_size <= total_bytes; off += ent_size) {
		const Elf_Rela* rela = (const Elf_Rela *)(table + off);
		uint32_t r_type = (uint32_t) ELF_R_TYPE(rela->r_info);
		uint32_t r_sym = (uint32_t) ELF_R_SYM(rela->r_info);
		void* target =
			elf_vaddr_to_ptr(load_bias, min_vaddr, max_vaddr, rela->r_offset, sizeof(uintptr_t));

		if (!target) {
			printf("RELA offset 0x%lx out of bounds.\n", (unsigned long)rela->r_offset);
			return -1;
		}

		uintptr_t* slot = (uintptr_t *) target;
		uintptr_t sym_addr = 0;

#ifdef ARCH_i386
		/* TODO: Simply just make this an #else */
		(void)symtab;
		(void)syment;
		(void)sym_addr;
		(void)slot;
		(void)r_sym;
		(void)applied_count;
		if (r_type != R_386_NONE) {
			printf("Unsupported DT_RELA type %u on i386.\n", (unsigned int)r_type);
			return -1;
		}
#elif defined(ARCH_x86_64)
		switch (r_type) {
		case R_X86_64_NONE:
			break;
		case R_X86_64_RELATIVE:
			*slot = (uintptr_t) (load_bias + (uintptr_t) rela->r_addend);
			(*applied_count)++;
			break;
		case R_X86_64_64:
			if (elf_resolve_symbol(symtab, syment, load_bias, r_sym, &sym_addr) != 0)
				return -1;
			*slot = (uintptr_t) (sym_addr + (uintptr_t) rela->r_addend);
			(*applied_count)++;
			break;
		case R_X86_64_GLOB_DAT:
		case R_X86_64_JUMP_SLOT:
			if (elf_resolve_symbol(symtab, syment, load_bias, r_sym, &sym_addr) != 0)
				return -1;
			*slot = sym_addr;
			(*applied_count)++;
			break;
		default:
			printf("Unsupported DT_RELA type %u.\n", (unsigned int)r_type);
			return -1;
		}
#elif defined(ARCH_riscv64)
		switch (r_type) {
		case R_RISCV_NONE:
			break;
		case R_RISCV_RELATIVE:
			*slot = (uintptr_t) (load_bias + (uintptr_t) rela->r_addend);
			(*applied_count)++;
			break;
		case R_RISCV_64:
			if (elf_resolve_symbol(symtab, syment, load_bias, r_sym, &sym_addr) != 0)
				return -1;
			*slot = (uintptr_t) (sym_addr + (uintptr_t) rela->r_addend);
			(*applied_count)++;
			break;
		case R_RISCV_JUMP_SLOT:
			if (elf_resolve_symbol(symtab, syment, load_bias, r_sym, &sym_addr) != 0)
				return -1;
			*slot = sym_addr;
			(*applied_count)++;
			break;
		default:
			printf("Unsupported DT_RELA type %u.\n", (unsigned int)r_type);
			return -1;
		}
#endif
	}
	return 0;
}

static int elf_apply_relr_table(const uint8_t* table, size_t total_bytes, size_t ent_size,
	uintptr_t load_bias, uintptr_t min_vaddr, uintptr_t max_vaddr, size_t* applied_count)
{
	if (ent_size != sizeof(Elf_Relr))
		return -1;

	uintptr_t where = 0;

	for (size_t off = 0; off + ent_size <= total_bytes; off += ent_size) {
		Elf_Relr entry = *(const Elf_Relr *)(table + off);

		if ((entry & 1) == 0) {
			uintptr_t* slot =
				(uintptr_t *) elf_vaddr_to_ptr(load_bias, min_vaddr, max_vaddr, (Elf_Addr) entry,
				sizeof(uintptr_t));

			if (!slot)
				return -1;
			*slot += load_bias;
			(*applied_count)++;
			where = (uintptr_t) entry + sizeof(uintptr_t);
		} else {
			Elf_Relr bits = entry >> 1;

			for (size_t bit = 0; bits != 0; bit++, bits >>= 1) {
				if (bits & 1) {
					uintptr_t* slot =
						(uintptr_t *) elf_vaddr_to_ptr(load_bias, min_vaddr, max_vaddr,
						(Elf_Addr) (where + bit * sizeof(uintptr_t)), sizeof(uintptr_t));

					if (!slot)
						return -1;
					*slot += load_bias;
					(*applied_count)++;
				}
			}
			where += (sizeof(Elf_Relr) * 8 - 1) * sizeof(uintptr_t);
		}
	}
	return 0;
}

static int elf_process_dynamic(const Elf_Phdr* dyn_phdr, uintptr_t load_bias, uintptr_t min_vaddr,
	uintptr_t max_vaddr, uintptr_t* out_init, uintptr_t* out_init_array, size_t* out_init_arraysz,
	size_t* out_reloc_count)
{
	const Elf_Dyn* dyn = (const Elf_Dyn *)elf_vaddr_to_ptr(load_bias, min_vaddr, max_vaddr,
		dyn_phdr->p_vaddr, dyn_phdr->p_memsz);

	if (!dyn) {
		terminal_writestring("PT_DYNAMIC outside loaded PT_LOAD segments.\n");
		return -1;
	}

	Elf_Addr rel_vaddr = 0, rela_vaddr = 0, jmprel_vaddr = 0, relr_vaddr = 0, symtab_vaddr = 0;
	Elf_Addr init_vaddr = 0, init_array_vaddr = 0;
	size_t rel_sz = 0, rela_sz = 0, pltrel_sz = 0, relr_sz = 0, init_array_sz = 0;
	size_t rel_ent = sizeof(Elf_Rel);
	size_t rela_ent = sizeof(Elf_Rela);
	size_t relr_ent = sizeof(Elf_Relr);
	size_t syment = sizeof(Elf_Sym);
	Elf_Word pltrel_type = 0;
	size_t max_entries = dyn_phdr->p_memsz / sizeof(Elf_Dyn);

	for (size_t i = 0; i < max_entries; i++) {
		if (dyn[i].d_tag == DT_NULL)
			break;

		switch (dyn[i].d_tag) {
		case DT_NEEDED:
			terminal_writestring("ELF requires shared libraries (DT_NEEDED).\n");
			return -1;
		case DT_REL:
			rel_vaddr = dyn[i].d_un.d_ptr;
			break;
		case DT_RELSZ:
			rel_sz = (size_t)dyn[i].d_un.d_val;
			break;
		case DT_RELENT:
			rel_ent = (size_t)dyn[i].d_un.d_val;
			break;
		case DT_RELA:
			rela_vaddr = dyn[i].d_un.d_ptr;
			break;
		case DT_RELASZ:
			rela_sz = (size_t)dyn[i].d_un.d_val;
			break;
		case DT_RELAENT:
			rela_ent = (size_t)dyn[i].d_un.d_val;
			break;
		case DT_JMPREL:
			jmprel_vaddr = dyn[i].d_un.d_ptr;
			break;
		case DT_PLTRELSZ:
			pltrel_sz = (size_t)dyn[i].d_un.d_val;
			break;
		case DT_PLTREL:
			pltrel_type = (Elf_Word) dyn[i].d_un.d_val;
			break;
		case DT_RELR:
			relr_vaddr = dyn[i].d_un.d_ptr;
			break;
		case DT_RELRSZ:
			relr_sz = (size_t)dyn[i].d_un.d_val;
			break;
		case DT_RELRENT:
			relr_ent = (size_t)dyn[i].d_un.d_val;
			break;
		case DT_SYMTAB:
			symtab_vaddr = dyn[i].d_un.d_ptr;
			break;
		case DT_SYMENT:
			syment = (size_t)dyn[i].d_un.d_val;
			break;
		case DT_INIT:
			init_vaddr = dyn[i].d_un.d_ptr;
			break;
		case DT_INIT_ARRAY:
			init_array_vaddr = dyn[i].d_un.d_ptr;
			break;
		case DT_INIT_ARRAYSZ:
			init_array_sz = (size_t)dyn[i].d_un.d_val;
			break;
		default:
			break;
		}
	}

	const uint8_t* symtab = NULL;

	if (symtab_vaddr != 0) {
		symtab = (const uint8_t *)elf_vaddr_to_ptr(load_bias, min_vaddr, max_vaddr, symtab_vaddr,
			syment);
	}

	size_t reloc_count = 0;

	if (rel_vaddr != 0 && rel_sz > 0) {
		const uint8_t* rel_table = (const uint8_t *)elf_vaddr_to_ptr(load_bias, min_vaddr,
			max_vaddr, rel_vaddr, rel_sz);

		if (!rel_table
			|| elf_apply_rel_table(rel_table, rel_sz, rel_ent, load_bias, min_vaddr, max_vaddr,
				symtab, syment, &reloc_count) != 0)
			return -1;
	}

	if (rela_vaddr != 0 && rela_sz > 0) {
		const uint8_t* rela_table = (const uint8_t *)elf_vaddr_to_ptr(load_bias, min_vaddr,
			max_vaddr, rela_vaddr, rela_sz);

		if (!rela_table
			|| elf_apply_rela_table(rela_table, rela_sz, rela_ent, load_bias, min_vaddr, max_vaddr,
				symtab, syment, &reloc_count) != 0)
			return -1;
	}

	if (jmprel_vaddr != 0 && pltrel_sz > 0) {
		const uint8_t* plt_table = (const uint8_t *)elf_vaddr_to_ptr(load_bias, min_vaddr,
			max_vaddr, jmprel_vaddr, pltrel_sz);

		if (!plt_table)
			return -1;

		if (pltrel_type == DT_RELA) {
			if (elf_apply_rela_table(plt_table, pltrel_sz, rela_ent, load_bias, min_vaddr,
					max_vaddr, symtab, syment, &reloc_count) != 0)
				return -1;
		} else {
			if (elf_apply_rel_table(plt_table, pltrel_sz, rel_ent, load_bias, min_vaddr, max_vaddr,
					symtab, syment, &reloc_count) != 0)
				return -1;
		}
	}

	if (relr_vaddr != 0 && relr_sz > 0) {
		const uint8_t* relr_table = (const uint8_t *)elf_vaddr_to_ptr(load_bias, min_vaddr,
			max_vaddr, relr_vaddr, relr_sz);

		if (!relr_table
			|| elf_apply_relr_table(relr_table, relr_sz, relr_ent, load_bias, min_vaddr, max_vaddr,
				&reloc_count) != 0)
			return -1;
	}

	*out_init = (init_vaddr != 0) ? (load_bias + (uintptr_t) init_vaddr) : 0;
	*out_init_array = (init_array_vaddr != 0) ? (load_bias + (uintptr_t) init_array_vaddr) : 0;
	*out_init_arraysz = init_array_sz;
	*out_reloc_count = reloc_count;
	return 0;
}

#define CLEANUP_LOAD_ELF \
	if (fileno >= 0) \
		close_fileno(fileno); \
	if (phdrs) \
		kfree(phdrs); \
	if (stack_mem) \
		kfree(stack_mem); \
	if (raw_image) \
		kfree(raw_image); \
	return

/* TODO: Later move these debug stuff into a Kconfig option */
void load_elf_from_filename(const char* filename, int argc, char** argv)
{
	int fileno = -1;
	Elf_Ehdr ehdr;
	Elf_Phdr* phdrs = NULL;
	void* raw_image = NULL;
	void* stack_mem = NULL;

	terminal_writestring("Loading ELF file.\n");
	fileno = open_fileno(filename);
	if (fileno < 0) {
		printf("Failed to open %s (%d).\n", filename, fileno);
		return;
	}

	terminal_writestring("Reading Elf_Ehdr.\n");
	if (elf_read_exact(fileno, &ehdr, sizeof(ehdr)) != 0) {
		terminal_writestring("Failed to read ELF header.\n");
		CLEANUP_LOAD_ELF;
	}

	if (elf_validate_header(&ehdr) != 0) {
		CLEANUP_LOAD_ELF;
	}
	size_t phdrs_size = (size_t)ehdr.e_phnum * sizeof(Elf_Phdr);

	phdrs = (Elf_Phdr *) kmalloc(phdrs_size);
	if (!phdrs) {
		terminal_writestring("Out of memory for program headers.\n");
		CLEANUP_LOAD_ELF;
	}

	if (seek_fileno(fileno, (ptrdiff_t)ehdr.e_phoff, SEEK_SET) < 0
		|| elf_read_exact(fileno, phdrs, phdrs_size) != 0) {
		terminal_writestring("Failed to read program headers.\n");
		CLEANUP_LOAD_ELF;
	}

	int has_load = 0;
	uintptr_t min_vaddr = 0;
	uintptr_t max_vaddr = 0;
	uintptr_t max_align = 0x1000;
	const Elf_Phdr* dyn_phdr = NULL;

	for (Elf_Half i = 0; i < ehdr.e_phnum; i++) {
		if (phdrs[i].p_type == PT_INTERP) {
			/* Why is this here? Because -pie -nostdlib without --no-dynamic-linker still emits
			   PT_INTERP. This is ignored. */
			terminal_writestring("PT_INTERP present (ignored).\n");
		} else if (phdrs[i].p_type == PT_DYNAMIC) {
			dyn_phdr = &phdrs[i];
		} else if (phdrs[i].p_type == PT_LOAD) {
			if (phdrs[i].p_memsz < phdrs[i].p_filesz) {
				terminal_writestring("Invalid PT_LOAD: p_memsz < p_filesz.\n");
				CLEANUP_LOAD_ELF;
			}
			if (phdrs[i].p_memsz == 0)
				continue;

			uintptr_t seg_start = (uintptr_t) phdrs[i].p_vaddr;
			uintptr_t seg_end = seg_start + (uintptr_t) phdrs[i].p_memsz;

			if (seg_end < seg_start) {
				terminal_writestring("PT_LOAD address overflow.\n");
				CLEANUP_LOAD_ELF;
			}

			if (!has_load) {
				min_vaddr = seg_start;
				max_vaddr = seg_end;
				has_load = 1;
			} else {
				if (seg_start < min_vaddr)
					min_vaddr = seg_start;
				if (seg_end > max_vaddr)
					max_vaddr = seg_end;
			}

			uintptr_t align = (uintptr_t) phdrs[i].p_align;

			if (align > max_align && (align & (align - 1)) == 0)
				max_align = align;
		}
	}

	if (!has_load || max_vaddr <= min_vaddr) {
		terminal_writestring("No loadable PT_LOAD segments found.\n");
		CLEANUP_LOAD_ELF;
	}

	terminal_writestring("Loading ELF image.\n");

	uintptr_t min_vaddr_aligned = min_vaddr & ~(max_align - 1);
	size_t image_size = (size_t)(max_vaddr - min_vaddr_aligned);

	raw_image = kmalloc(image_size + max_align - 1);
	if (!raw_image) {
		terminal_writestring("Out of memory for ELF image.\n");
		CLEANUP_LOAD_ELF;
	}

	uintptr_t aligned_base = ((uintptr_t) raw_image + max_align - 1) & ~(max_align - 1);

	uintptr_t load_bias = aligned_base - min_vaddr_aligned;

	memset((void *)aligned_base, 0, image_size);

	for (Elf_Half i = 0; i < ehdr.e_phnum; i++) {
		if (phdrs[i].p_type != PT_LOAD || phdrs[i].p_filesz == 0)
			continue;

		void* seg_dest = (void *)(load_bias + (uintptr_t) phdrs[i].p_vaddr);

		if (seek_fileno(fileno, (ptrdiff_t)phdrs[i].p_offset, SEEK_SET) < 0
			|| elf_read_exact(fileno, seg_dest, (size_t)phdrs[i].p_filesz) != 0) {
			terminal_writestring("Failed to read PT_LOAD segment from disk.\n");
			CLEANUP_LOAD_ELF;
		}
	}

	terminal_writestring("ELF image loaded.\n");

	close_fileno(fileno);
	fileno = -1;
	kfree(phdrs);
	phdrs = NULL;

	uintptr_t init_addr = 0;
	uintptr_t init_array_addr = 0;
	size_t init_array_sz = 0;
	size_t reloc_count = 0;

	if (dyn_phdr) {
		if (elf_process_dynamic(dyn_phdr, load_bias, min_vaddr_aligned, max_vaddr, &init_addr,
				&init_array_addr, &init_array_sz, &reloc_count) != 0) {
			terminal_writestring("Failed to process dynamic relocations.\n");
			CLEANUP_LOAD_ELF;
		}
	}
#ifdef ARCH_riscv64
	/* RISC-V, always needing something... */
	__asm__ volatile ("fence.i":::"memory");
#endif

	Elf_Addr raw_entry = get_elf_entry(ehdr);

	if (raw_entry < min_vaddr_aligned || raw_entry >= max_vaddr) {
		terminal_writestring("ELF entry point outside loaded segments.\n");
		CLEANUP_LOAD_ELF;
	}
	uintptr_t entry_addr = load_bias + (uintptr_t) raw_entry;

	stack_mem = kmalloc(ELF_TEST_STACK_SIZE);
	if (!stack_mem) {
		terminal_writestring("Out of memory for ELF stack.\n");
		CLEANUP_LOAD_ELF;
	}
	uintptr_t stack_top = ((uintptr_t) stack_mem + ELF_TEST_STACK_SIZE) & ~(uintptr_t) 0xF;

	printf("ELF loaded and ready to execute! Some \"boring\" debug info:\n");
	printf("  Load bias:   0x%lx (%lu bytes)\n", (unsigned long)load_bias,
		(unsigned long)image_size);
	printf("  Relocations: %lu applied\n", (unsigned long)reloc_count);
	printf("  Entry point: 0x%lx\n", (unsigned long)entry_addr);
	printf("  Stack top:   0x%lx (%u bytes)\n", (unsigned long)stack_top,
		(unsigned int)ELF_TEST_STACK_SIZE);
	if (init_addr || init_array_sz) {
		printf("  DT_INIT:     0x%lx, DT_INIT_ARRAY: 0x%lx (%lu bytes)\n",
			(unsigned long)init_addr, (unsigned long)init_array_addr, (unsigned long)init_array_sz);
	}

	/* Everything is ready for the ELF. Except executing. Here's how we may be able to do it. 1. If 
	   init_addr != 0, call ((void (*)(void))init_addr)(). 2. If init_array_sz != 0, iterate (void
	   (**)(void))init_array_addr and call non-NULL entries. 3. Switch SP/ESP/RSP to stack_top
	   (pushing SysV argc/argv/envp/auxv if _start expects them, or calling ((void
	   (*)(void))entry_addr)() for a bare C entry point). 4. After the ELF returns or exits,
	   kfree(stack_mem) and kfree(raw_image). At this time we stop before executing and free the
	   temporary allocations. */

	CLEANUP_LOAD_ELF;
}

#endif
