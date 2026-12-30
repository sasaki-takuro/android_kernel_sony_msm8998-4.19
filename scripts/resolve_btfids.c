// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal self-contained resolve_btfids host tool for Linux 4.19 Kbuild.
 *
 * Resolves .BTF_ids section symbols (__BTF_ID__{struct,union,typedef,func}__*
 * and __BTF_ID__set__*) in vmlinux against the embedded .BTF section, matching
 * the layout defined in include/linux/btf_ids.h without external libelf/libbpf
 * host library dependencies so Android hermetic builds work out of the box.
 */

#include <ctype.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define BTF_MAGIC		0xeB9F
#define BTF_VERSION		1

#define BTF_KIND_INT		1
#define BTF_KIND_PTR		2
#define BTF_KIND_ARRAY		3
#define BTF_KIND_STRUCT		4
#define BTF_KIND_UNION		5
#define BTF_KIND_ENUM		6
#define BTF_KIND_FWD		7
#define BTF_KIND_TYPEDEF	8
#define BTF_KIND_VOLATILE	9
#define BTF_KIND_CONST		10
#define BTF_KIND_RESTRICT	11
#define BTF_KIND_FUNC		12
#define BTF_KIND_FUNC_PROTO	13
#define BTF_KIND_VAR		14
#define BTF_KIND_DATASEC	15
#define BTF_KIND_MAX		BTF_KIND_DATASEC

struct btf_hdr {
	uint16_t magic;
	uint8_t  version;
	uint8_t  flags;
	uint32_t hdr_len;
	uint32_t type_off;
	uint32_t type_len;
	uint32_t str_off;
	uint32_t str_len;
};

struct btf_t {
	uint32_t name_off;
	uint32_t info;
	uint32_t size_or_type;
};

struct btf_entry {
	const char *name;
	uint32_t kind;
	uint32_t id;
};

struct set_fixup {
	uint64_t off;
	uint64_t size;
	const char *name;
};

static int cmp_u32(const void *a, const void *b)
{
	uint32_t va = *(const uint32_t *)a;
	uint32_t vb = *(const uint32_t *)b;

	return (va > vb) - (va < vb);
}

static uint32_t find_btf_id(const struct btf_entry *entries, size_t nr_entries,
			    uint32_t kind, const char *name)
{
	size_t i;

	for (i = 0; i < nr_entries; i++) {
		if (entries[i].kind == kind && strcmp(entries[i].name, name) == 0)
			return entries[i].id;
	}
	return 0;
}

/*
 * Strip trailing "__<digits>" counter added by BTF_ID() in btf_ids.h.
 */
static int extract_target_name(const char *rest, char *buf, size_t bufsz)
{
	const char *end = rest + strlen(rest);
	const char *p = end;
	size_t len;

	while (p > rest && isdigit((unsigned char)p[-1]))
		p--;
	if (p == end || p - rest < 3 || p[-1] != '_' || p[-2] != '_')
		return -1;

	len = (size_t)((p - 2) - rest);
	if (len == 0 || len >= bufsz)
		return -1;

	memcpy(buf, rest, len);
	buf[len] = '\0';
	return 0;
}

int main(int argc, char **argv)
{
	const char *path;
	int fd;
	struct stat st;
	uint8_t *map;
	Elf64_Ehdr *ehdr;
	Elf64_Shdr *shdrs;
	const char *shstrtab;
	Elf64_Shdr *btf_sh = NULL;
	Elf64_Shdr *btf_ids_sh = NULL;
	Elf64_Shdr *symtab_sh = NULL;
	uint16_t btf_ids_shndx = 0;
	uint16_t i;

	if (argc != 2) {
		fprintf(stderr, "Usage: %s <vmlinux>\n", argv[0]);
		return 1;
	}
	path = argv[1];

	fd = open(path, O_RDWR);
	if (fd < 0) {
		perror(path);
		return 1;
	}
	if (fstat(fd, &st) < 0) {
		perror("fstat");
		close(fd);
		return 1;
	}

	map = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		perror("mmap");
		close(fd);
		return 1;
	}

	ehdr = (Elf64_Ehdr *)map;
	if (st.st_size < (off_t)sizeof(Elf64_Ehdr) ||
	    memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 ||
	    ehdr->e_ident[EI_CLASS] != ELFCLASS64 ||
	    ehdr->e_ident[EI_DATA] != ELFDATA2LSB) {
		fprintf(stderr, "resolve_btfids: unsupported ELF format in %s\n", path);
		munmap(map, (size_t)st.st_size);
		close(fd);
		return 1;
	}

	shdrs = (Elf64_Shdr *)(map + ehdr->e_shoff);
	shstrtab = (const char *)(map + shdrs[ehdr->e_shstrndx].sh_offset);

	for (i = 0; i < ehdr->e_shnum; i++) {
		const char *sname = shstrtab + shdrs[i].sh_name;

		if (strcmp(sname, ".BTF") == 0) {
			btf_sh = &shdrs[i];
		} else if (strcmp(sname, ".BTF_ids") == 0) {
			btf_ids_sh = &shdrs[i];
			btf_ids_shndx = i;
		} else if (shdrs[i].sh_type == SHT_SYMTAB) {
			symtab_sh = &shdrs[i];
		}
	}

	if (!btf_ids_sh || btf_ids_sh->sh_size == 0) {
		munmap(map, (size_t)st.st_size);
		close(fd);
		return 0;
	}
	if (!btf_sh || !symtab_sh) {
		fprintf(stderr, "resolve_btfids: missing .BTF or .symtab section\n");
		munmap(map, (size_t)st.st_size);
		close(fd);
		return 1;
	}

	/* Parse .BTF section */
	const uint8_t *btf_base = map + btf_sh->sh_offset;
	const struct btf_hdr *bh = (const struct btf_hdr *)btf_base;

	if (btf_sh->sh_size < sizeof(*bh) || bh->magic != BTF_MAGIC || bh->version != BTF_VERSION) {
		fprintf(stderr, "resolve_btfids: invalid .BTF header\n");
		munmap(map, (size_t)st.st_size);
		close(fd);
		return 1;
	}

	const uint8_t *type_cur = btf_base + bh->hdr_len + bh->type_off;
	const uint8_t *type_end = type_cur + bh->type_len;
	const char *btf_str = (const char *)(btf_base + bh->hdr_len + bh->str_off);

	size_t cap_entries = 16384;
	size_t nr_entries = 0;
	struct btf_entry *entries = malloc(cap_entries * sizeof(*entries));
	if (!entries) {
		perror("malloc");
		munmap(map, (size_t)st.st_size);
		close(fd);
		return 1;
	}

	uint32_t type_id = 1;
	while (type_cur < type_end) {
		const struct btf_t *t = (const struct btf_t *)type_cur;
		uint32_t kind = (t->info >> 24) & 0x1f;
		uint32_t vlen = t->info & 0xffff;
		size_t extra = 0;

		type_cur += sizeof(*t);
		switch (kind) {
		case BTF_KIND_INT:
			extra = 4;
			break;
		case BTF_KIND_PTR:
		case BTF_KIND_FWD:
		case BTF_KIND_TYPEDEF:
		case BTF_KIND_VOLATILE:
		case BTF_KIND_CONST:
		case BTF_KIND_RESTRICT:
		case BTF_KIND_FUNC:
			extra = 0;
			break;
		case BTF_KIND_ARRAY:
			extra = 12;
			break;
		case BTF_KIND_STRUCT:
		case BTF_KIND_UNION:
			extra = (size_t)vlen * 12;
			break;
		case BTF_KIND_ENUM:
			extra = (size_t)vlen * 8;
			break;
		case BTF_KIND_FUNC_PROTO:
			extra = (size_t)vlen * 8;
			break;
		case BTF_KIND_VAR:
			extra = 4;
			break;
		case BTF_KIND_DATASEC:
			extra = (size_t)vlen * 12;
			break;
		default:
			fprintf(stderr, "resolve_btfids: unsupported BTF kind %u at type_id %u\n",
				kind, type_id);
			free(entries);
			munmap(map, (size_t)st.st_size);
			close(fd);
			return 1;
		}

		if (t->name_off < bh->str_len && t->name_off > 0 &&
		    (kind == BTF_KIND_STRUCT || kind == BTF_KIND_UNION ||
		     kind == BTF_KIND_TYPEDEF || kind == BTF_KIND_FUNC)) {
			if (nr_entries == cap_entries) {
				cap_entries *= 2;
				struct btf_entry * tmp = realloc(entries, cap_entries * sizeof(*entries));
				if (!tmp) {
					perror("realloc");
					free(entries);
					munmap(map, (size_t)st.st_size);
					close(fd);
					return 1;
				}
				entries = tmp;
			}
			entries[nr_entries].name = btf_str + t->name_off;
			entries[nr_entries].kind = kind;
			entries[nr_entries].id = type_id;
			nr_entries++;
		}

		type_cur += extra;
		type_id++;
	}

	/* Walk .symtab for symbols inside .BTF_ids */
	const Elf64_Sym *syms = (const Elf64_Sym *)(map + symtab_sh->sh_offset);
	size_t nr_syms = symtab_sh->sh_size / sizeof(Elf64_Sym);
	const char *strtab = (const char *)(map + shdrs[symtab_sh->sh_link].sh_offset);
	uint8_t *ids_data = map + btf_ids_sh->sh_offset;

	size_t cap_sets = 64;
	size_t nr_sets = 0;
	struct set_fixup *sets = malloc(cap_sets * sizeof(*sets));
	if (!sets) {
		perror("malloc sets");
		free(entries);
		munmap(map, (size_t)st.st_size);
		close(fd);
		return 1;
	}

	static const struct {
		const char *prefix;
		size_t plen;
		uint32_t kind;
	} prefixes[] = {
		{ "__BTF_ID__struct__",  18, BTF_KIND_STRUCT  },
		{ "__BTF_ID__union__",   17, BTF_KIND_UNION   },
		{ "__BTF_ID__typedef__", 19, BTF_KIND_TYPEDEF },
		{ "__BTF_ID__func__",    16, BTF_KIND_FUNC    },
	};

	size_t s;
	int failed = 0;

	for (s = 0; s < nr_syms; s++) {
		const Elf64_Sym *sym = &syms[s];
		const char *sname;
		uint64_t off;
		size_t p;

		if (sym->st_shndx != btf_ids_shndx)
			continue;

		sname = strtab + sym->st_name;
		if (strncmp(sname, "__BTF_ID__", 10) != 0)
			continue;

		if (ehdr->e_type == ET_REL)
			off = sym->st_value;
		else
			off = sym->st_value - btf_ids_sh->sh_addr;

		if (strncmp(sname, "__BTF_ID__set__", 15) == 0) {
			if (off + sym->st_size > btf_ids_sh->sh_size || sym->st_size < 4) {
				fprintf(stderr, "resolve_btfids: invalid set %s bounds\n", sname);
				failed = 1;
				break;
			}
			if (nr_sets == cap_sets) {
				cap_sets *= 2;
				struct set_fixup *tmp = realloc(sets, cap_sets * sizeof(*sets));
				if (!tmp) {
					perror("realloc sets");
					failed = 1;
					break;
				}
				sets = tmp;
			}
			sets[nr_sets].off = off;
			sets[nr_sets].size = sym->st_size;
			sets[nr_sets].name = sname + 15;
			nr_sets++;
			continue;
		}

		for (p = 0; p < sizeof(prefixes) / sizeof(prefixes[0]); p++) {
			if (strncmp(sname, prefixes[p].prefix, prefixes[p].plen) == 0) {
				char tname[256];
				uint32_t id;

				if (extract_target_name(sname + prefixes[p].plen,
							tname, sizeof(tname)) < 0) {
					fprintf(stderr, "resolve_btfids: malformed symbol %s\n", sname);
					failed = 1;
					break;
				}
				if (off + 4 > btf_ids_sh->sh_size) {
					fprintf(stderr, "resolve_btfids: out-of-range symbol %s\n", sname);
					failed = 1;
					break;
				}
				id = find_btf_id(entries, nr_entries, prefixes[p].kind, tname);
				if (id == 0) {
					fprintf(stderr, "WARN: resolve_btfids: unresolved symbol %s\n",
						tname);
				} else {
					memcpy(ids_data + off, &id, sizeof(id));
				}
				break;
			}
		}
		if (failed)
			break;
	}

	if (!failed) {
		for (s = 0; s < nr_sets; s++) {
			uint32_t cnt = (uint32_t)(sets[s].size / 4) - 1;
			uint32_t *arr = (uint32_t *)(ids_data + sets[s].off);

			arr[0] = cnt;
			if (cnt > 1)
				qsort(&arr[1], cnt, sizeof(uint32_t), cmp_u32);
		}
	}

	if (msync(map, (size_t)st.st_size, MS_SYNC) < 0) {
		perror("msync");
		failed = 1;
	}

	free(sets);
	free(entries);
	munmap(map, (size_t)st.st_size);
	close(fd);
	return failed ? 1 : 0;
}
