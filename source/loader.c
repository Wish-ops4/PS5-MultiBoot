#include "loader.h"
#include "config.h"
#include "firmware.h"
#include "linux.h"
#include "utils.h"
#include "webui.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <sys/stat.h>

const char *file_paths[] = {
    "/mnt/usb0/",           "/mnt/usb1/",           "/mnt/usb2/",
    "/mnt/usb3/",           "/mnt/ext1/",           "/mnt/usb0/PS5/Linux/",
    "/mnt/usb1/PS5/Linux/", "/mnt/usb2/PS5/Linux/", "/mnt/usb3/PS5/Linux/",
    "/data/",
};

/* Runtime search paths / overrides, optionally set by the WebUI before boot. */
static const char **active_paths = file_paths;
static int active_num_paths = (int)(sizeof(file_paths) / sizeof(file_paths[0]));

/* Packed "key\0val\0key\0val\0" pairs from the WebUI, or NULL. */
static char *webui_overrides = NULL;
static char *webui_overrides_end = NULL;

/* Boot/install selection set by the WebUI (passed to the kernel cmdline). */
static char webui_image[WEBUI_VAL_LEN] = {0};
static char webui_target[64] = {0};
static int webui_size_gb = 0;
static int webui_mode = WEBUI_MODE_BOOT;
static int webui_vram_mb = 0;


/* Read the ext4 volume label from a .img file (superblock at offset 1024). */
static void read_ext4_label(const char *imgpath, char *label, size_t labsize) {
  label[0] = 0;
  if (!imgpath || !imgpath[0]) return;
  int fd = open(imgpath, O_RDONLY);
  if (fd < 0) return;
  /* ext4 superblock starts at byte 1024 */
  if (lseek(fd, 1024, SEEK_SET) < 0) { close(fd); return; }
  unsigned char sb[1024];
  if (read(fd, sb, sizeof(sb)) != (ssize_t)sizeof(sb)) { close(fd); return; }
  close(fd);
  /* s_volume_name is at offset 0x38 (56) within the superblock, 16 bytes */
  size_t off = 0x38;
  size_t n = 0;
  while (n < 16 && n < labsize - 1 && sb[off + n] != 0) {
    label[n] = (char)sb[off + n];
    n++;
  }
  label[n] = 0;
}

/* Folders scanned for the Linux boot files, in order:
 *  - /mnt/   every folder inside it: /mnt/usb0/, /mnt/usb0/PS5/Linux/,
 *            an M.2 SSD mounted there, anything else the console mounted
 *  - /data/  the PS5 internal storage (/data/, /data/PS5/Linux/, ...)
 * Each folder is searched together with its subfolders, so the old
 * /mnt/usbN/ and /mnt/usbN/PS5/Linux/ layouts keep working. */
static const char *boot_roots[] = {
    "/mnt/",
    "/data/",
};
static const int boot_root_count =
    (int)(sizeof(boot_roots) / sizeof(boot_roots[0]));
#define BOOT_SCAN_DEPTH 8

/* Look for `filename` in `dir`, scanning subfolders up to BOOT_SCAN_DEPTH
 * levels deep. Returns the size of the file, or -1 when not found; the full
 * path is written to out. */
static long find_in_dir(const char *dir, const char *filename, char *out,
                       size_t outsz, int depth) {
  char full_path[512];
  struct stat st;

  if (filename[0] == '/')
    snprintf(full_path, sizeof(full_path), "%s", filename);
  else
    snprintf(full_path, sizeof(full_path), "%s%s", dir, filename);

  if (stat(full_path, &st) == 0) {
    notify("File '%s' found in '%s'\n", filename, full_path);
    snprintf(out, outsz, "%s", full_path);
    return (long)st.st_size;
  }

  if (depth <= 0)
    return -1;

  DIR *d = opendir(dir);
  if (!d)
    return -1;
  struct dirent *e;
  long ret = -1;
  while ((e = readdir(d)) != NULL) {
    if (e->d_name[0] == '.')
      continue;
    char sub[512];
    snprintf(sub, sizeof(sub), "%s%s/", dir, e->d_name);
    ret = find_in_dir(sub, filename, out, outsz, depth - 1);
    if (ret >= 0) {
      closedir(d);
      return ret;
    }
  }
  closedir(d);
  return -1;
}

long find_and_get_size_of_file(const char *filename, char *found_path);
int find_and_read_file(const char *filename, void *buf, size_t bufsize);

void loader_set_paths_from_webui(const struct webui_settings *s) {
  if (!s || s->num_paths <= 0)
    return;
  /* s->paths is an array of char[]; build a pointer table into it. */
  static const char *ptrs[WEBUI_MAX_PATHS];
  int n = s->num_paths;
  if (n > WEBUI_MAX_PATHS)
    n = WEBUI_MAX_PATHS;
  for (int i = 0; i < n; i++)
    ptrs[i] = s->paths[i];
  active_paths = ptrs;
  active_num_paths = n;
}

void loader_set_overrides_from_webui(const struct webui_settings *s) {
  free(webui_overrides);
  webui_overrides = NULL;
  webui_overrides_end = NULL;
  if (!s || s->num_overrides <= 0)
    return;

  /* Compute packed size: for each pair, key + NUL + val + NUL. */
  size_t need = 0;
  for (int i = 0; i < s->num_overrides; i++)
    need += strlen(s->override_keys[i]) + 1 + strlen(s->override_vals[i]) + 1;
  need += 1;

  char *buf = malloc(need);
  if (!buf)
    return;
  char *p = buf;
  for (int i = 0; i < s->num_overrides; i++) {
    size_t k = strlen(s->override_keys[i]) + 1;
    size_t v = strlen(s->override_vals[i]) + 1;
    memcpy(p, s->override_keys[i], k);
    p += k;
    memcpy(p, s->override_vals[i], v);
    p += v;
  }
  *p = 0;
  webui_overrides = buf;
  webui_overrides_end = buf + need;
}

void loader_set_boot_from_webui(const struct webui_settings *s) {
  webui_image[0] = 0;
  webui_target[0] = 0;
  webui_size_gb = 0;
  webui_mode = WEBUI_MODE_BOOT;
  webui_vram_mb = 0;
  if (!s)
    return;
  snprintf(webui_image, sizeof(webui_image), "%s", s->image);
  snprintf(webui_target, sizeof(webui_target), "%s", s->target);
  webui_size_gb = s->size_gb;
  webui_mode = s->mode;
  webui_vram_mb = s->vram_mb;
}

/* Look up `filename` in a packed key\\0val\\0 list. Returns val or NULL. */
static const char *lookup_packed(const char *list, const char *list_end,
                                 const char *filename) {
  if (!list)
    return NULL;
  size_t needle_len = strlen(filename);
  for (const char *p = list; p < list_end;) {
    size_t key_len = strlen(p);
    if (key_len == needle_len && !strncmp(p, filename, needle_len))
      return p + key_len + 1;
    p += key_len + 1 + strlen(p + key_len + 1) + 1;
  }
  return NULL;
}

static const char *get_overridden_filename(const char *filename) {
  /* WebUI overrides take precedence. */
  const char *from_webui = lookup_packed(webui_overrides, webui_overrides_end,
                                         filename);
  if (from_webui)
    return from_webui;

  static int state = 0;
  static char *overrides_start = NULL;
  static char *overrides_end = NULL;

  if (state == 0) {
    state = 1;
    char found_path[256];
    ssize_t size = find_and_get_size_of_file("path-override.txt", found_path);
    if (size > 0) {
      overrides_start = malloc(size + 1);
      overrides_end = overrides_start + size + 1;
      if (read_file(found_path, overrides_start, size) == size) {
        state = 2;
        for (char *p = overrides_start; p < overrides_end; p++)
          if (*p == '\n')
            *p = 0;
        // make sure the last string is null-terminated
        overrides_start[size] = 0;
      }
    }
  }

  // overrides not found, or unreadable, or currently looking for it
  if (state == 1)
    return filename;

  size_t needle_len = strlen(filename);
  for (const char *p = overrides_start; p < overrides_end;) {
    size_t haystack_len = strlen(p);
    if (haystack_len > needle_len && !strncmp(p, filename, needle_len) &&
        p[needle_len] == '=')
      return p + needle_len + 1;
    p += haystack_len + 1;
  }

  // haven't found an override, return original filename
  return filename;
}

long find_and_get_size_of_file(const char *filename, char *found_path) {
  char full_path[256];
  long size = -1;

  filename = get_overridden_filename(filename);

  for (int i = 0; i < active_num_paths; i++) {
    size = find_in_dir(active_paths[i], filename, full_path, sizeof(full_path),
                       BOOT_SCAN_DEPTH);
    if (size >= 0) {
      strcpy(found_path, full_path);
      return size;
    }
  }
  for (int r = 0; r < boot_root_count; r++) {
    size = find_in_dir(boot_roots[r], filename, full_path, sizeof(full_path),
                       BOOT_SCAN_DEPTH);
    if (size >= 0) {
      strcpy(found_path, full_path);
      return size;
    }
  }

  return -1;
}

int find_and_read_file(const char *filename, void *buf, size_t bufsize) {
  char full_path[256];

  for (int i = 0; i < active_num_paths; i++) {
    long size = find_in_dir(active_paths[i], filename, full_path, sizeof(full_path),
                            BOOT_SCAN_DEPTH);
    if (size >= 0)
      return read_file(full_path, buf, bufsize);
  }
  for (int r = 0; r < boot_root_count; r++) {
    long size = find_in_dir(boot_roots[r], filename, full_path, sizeof(full_path),
                            BOOT_SCAN_DEPTH);
    if (size >= 0)
      return read_file(full_path, buf, bufsize);
  }

  return -1;
}

int read_file(const char *path, void *buf, size_t bufsize) {
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return fd;
  int r = read(fd, buf, bufsize);
  close(fd);
  return r;
}

void trim_newline(char *s) {
  while (*s != '\0') {
    if (*s == '\r' || *s == '\n') {
      *s = '\0';
      break;
    }
    s++;
  }
}

/* Read-only diagnostic: report whether the image contains a file name. Names
 * are stored as plain bytes in ext4 directory entries, so a scan finds them. */
static void diag_image_contains(const char *img, const char *needle) {
  int fd = open(img, O_RDONLY);
  if (fd < 0) {
    notify("Diag: cannot open image for search\n");
    return;
  }
  size_t nl = strlen(needle);
  static unsigned char chunk[1 << 20];
  size_t keep = nl - 1;
  size_t carry = 0;
  off_t pos = 0;
  int hit = 0;
  for (;;) {
    ssize_t n = pread(fd, chunk + carry, sizeof(chunk) - carry, pos);
    if (n <= 0)
      break;
    size_t total = carry + (size_t)n;
    int found = 0;
    for (size_t i = 0; i + nl <= total && !found; i++)
      found = memcmp(chunk + i, needle, nl) == 0;
    if (found) {
      hit = 1;
      break;
    }
    carry = total >= keep ? keep : total;
    memmove(chunk, chunk + total - carry, carry);
    pos += n;
  }
  close(fd);
  notify("Diag: %s %s in image\n", needle, hit ? "found" : "not found");
}

/* Reads boot files from the FAT32 partition of a GPT disk image. */
struct fat_vol {
  uint64_t off; /* byte offset of the FAT32 partition */
  uint32_t bps, spc, reserved, fatsz, rootclus;
  uint8_t nfats;
};

static int fat_mount(int fd, struct fat_vol *v) {
  unsigned char hdr[512];
  if (pread(fd, hdr, sizeof(hdr), 512) != (ssize_t)sizeof(hdr) ||
      memcmp(hdr, "EFI PART", 8) != 0)
    return -1;
  uint64_t ent_lba = 0;
  uint32_t nent = 0, esz = 0;
  memcpy(&ent_lba, hdr + 72, 8);
  memcpy(&nent, hdr + 80, 4);
  memcpy(&esz, hdr + 84, 4);
  if (esz < 128 || esz > 512)
    esz = 128;
  if (nent > 128)
    nent = 128;
  for (uint32_t i = 0; i < nent; i++) {
    unsigned char ent[512];
    if (pread(fd, ent, esz, (off_t)(ent_lba * 512 + (uint64_t)i * esz)) !=
        (ssize_t)esz)
      break;
    uint64_t first = 0;
    memcpy(&first, ent + 32, 8);
    if (first == 0)
      continue;
    unsigned char bs[512];
    if (pread(fd, bs, sizeof(bs), (off_t)(first * 512)) != (ssize_t)sizeof(bs))
      continue;
    if (memcmp(bs + 82, "FAT32", 5) != 0)
      continue;
    v->off = first * 512;
    v->bps = (uint32_t)(bs[11] | (bs[12] << 8));
    v->spc = bs[13];
    v->reserved = (uint32_t)(bs[14] | (bs[15] << 8));
    v->nfats = bs[16];
    v->fatsz = (uint32_t)bs[36] | ((uint32_t)bs[37] << 8) |
               ((uint32_t)bs[38] << 16) | ((uint32_t)bs[39] << 24);
    v->rootclus = (uint32_t)bs[44] | ((uint32_t)bs[45] << 8) |
                  ((uint32_t)bs[46] << 16) | ((uint32_t)bs[47] << 24);
    if (v->bps == 0 || v->spc == 0 || v->rootclus < 2)
      return -1;
    return 0;
  }
  return -1;
}

static uint64_t fat_cluster_off(const struct fat_vol *v, uint32_t clus) {
  uint64_t sec = (uint64_t)v->reserved + (uint64_t)v->nfats * v->fatsz +
                 (uint64_t)(clus - 2) * v->spc;
  return v->off + sec * v->bps;
}

static uint32_t fat_next(int fd, const struct fat_vol *v, uint32_t clus) {
  uint32_t next = 0;
  uint64_t off = v->off + (uint64_t)v->reserved * v->bps + (uint64_t)clus * 4;
  if (pread(fd, &next, 4, (off_t)off) != 4)
    return 0x0FFFFFFF;
  return next & 0x0FFFFFFF;
}

/* Finds a file by its 8.3 name in the FAT32 root. Returns 0 and fills the
 * first cluster and size, or -1 if not found. */
static int fat_find(int fd, const struct fat_vol *v, const char *name83,
                    uint32_t *first, uint32_t *size) {
  char want[11];
  memset(want, ' ', sizeof(want));
  size_t dot = strcspn(name83, ".");
  memcpy(want, name83, dot > 8 ? 8 : dot);
  if (name83[dot]) {
    size_t ext = strlen(name83 + dot + 1);
    memcpy(want + 8, name83 + dot + 1, ext > 3 ? 3 : ext);
  }

  uint32_t clus = v->rootclus;
  size_t csz = (size_t)v->spc * v->bps;
  unsigned char *dir = malloc(csz);
  if (!dir)
    return -1;
  int found = -1;
  while (clus >= 2 && clus < 0x0FFFFFF8 && found < 0) {
    if (pread(fd, dir, csz, (off_t)fat_cluster_off(v, clus)) != (ssize_t)csz)
      break;
    for (size_t e = 0; e + 32 <= csz; e += 32) {
      if (dir[e] == 0x00)
        goto done;
      if (dir[e] == 0xE5 || dir[e + 11] == 0x0F || (dir[e + 11] & 0x08))
        continue;
      if (memcmp(dir + e, want, 11) == 0) {
        *first = (uint32_t)dir[e + 26] | ((uint32_t)dir[e + 27] << 8) |
                 ((uint32_t)dir[e + 20] << 16) | ((uint32_t)dir[e + 21] << 24);
        *size = (uint32_t)dir[e + 28] | ((uint32_t)dir[e + 29] << 8) |
                ((uint32_t)dir[e + 30] << 16) | ((uint32_t)dir[e + 31] << 24);
        found = 0;
        break;
      }
    }
    clus = fat_next(fd, v, clus);
  }
done:
  free(dir);
  return found;
}

/* Size of a boot file inside the selected image, or -1. */
static long fat_file_size(const char *img, const char *name83) {
  int fd = open(img, O_RDONLY);
  if (fd < 0)
    return -1;
  struct fat_vol v;
  uint32_t first = 0, size = 0;
  long r = -1;
  if (fat_mount(fd, &v) == 0 && fat_find(fd, &v, name83, &first, &size) == 0)
    r = (long)size;
  close(fd);
  return r;
}

/* Reads a boot file from the selected image into buf. Returns bytes read. */
static long fat_read_file(const char *img, const char *name83, void *buf,
                          size_t cap) {
  int fd = open(img, O_RDONLY);
  if (fd < 0)
    return -1;
  struct fat_vol v;
  uint32_t first = 0, size = 0;
  long r = -1;
  if (fat_mount(fd, &v) != 0 || fat_find(fd, &v, name83, &first, &size) != 0 ||
      size > cap) {
    close(fd);
    return -1;
  }
  size_t csz = (size_t)v.spc * v.bps;
  uint32_t clus = first;
  size_t got = 0;
  while (clus >= 2 && clus < 0x0FFFFFF8 && got < size) {
    size_t n = size - got < csz ? size - got : csz;
    if (pread(fd, (char *)buf + got, n, (off_t)fat_cluster_off(&v, clus)) !=
        (ssize_t)n)
      goto out;
    got += n;
    clus = fat_next(fd, &v, clus);
  }
  if (got == size)
    r = (long)got;
out:
  close(fd);
  return r;
}

int fetch_linux(struct linux_info *info) {
  if (webui_image[0])
    diag_image_contains(webui_image, "pcieuartiw620_combo_v1.bin");
  char bzimage_path[256] = "";
  char initrd_path[256] = "";

  long bzimage_size = find_and_get_size_of_file("bzImage", bzimage_path);
  int bz_from_img = 0;
  if (bzimage_size < 0 && webui_image[0]) {
    bzimage_size = fat_file_size(webui_image, "BZIMAGE");
    bz_from_img = 1;
  }
  if (bzimage_size < 0) {
    notify("File bzImage not found at default paths - Aborting\n");
    return -1;
  }

  void *bzimage =
      mmap(NULL, ALIGN_UP((size_t)bzimage_size, PAGE_SIZE), PROT_READ | PROT_WRITE,
           MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (bzimage == MAP_FAILED) {
    notify("[-] Error could not allocate bzimage.\n");
    return -1;
  }

  int rd = bz_from_img
               ? (int)fat_read_file(webui_image, "BZIMAGE", bzimage,
                                    ALIGN_UP((size_t)bzimage_size, PAGE_SIZE))
               : read_file(bzimage_path, bzimage,
                           ALIGN_UP((size_t)bzimage_size, PAGE_SIZE));
  if (rd < 0) {
    notify("Something went wrong while reading bzImage - Aborting\n");
    return -1;
  }
  bzimage_size = rd;

  long initrd_size = find_and_get_size_of_file("initrd.img", initrd_path);
  int initrd_from_img = 0;
  if (initrd_size < 0 && webui_image[0]) {
    initrd_size = fat_file_size(webui_image, "INITRD.IMG");
    initrd_from_img = 1;
  }
  if (initrd_size < 0) {
    notify("File initrd.img not found at default paths - Aborting\n");
    return -1;
  }

  void *initrd =
      mmap(NULL, ALIGN_UP((size_t)initrd_size, PAGE_SIZE), PROT_READ | PROT_WRITE,
           MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (initrd == MAP_FAILED) {
    notify("[-] Error could not allocate initrd.\n");
    return -1;
  }

  rd = initrd_from_img
           ? (int)fat_read_file(webui_image, "INITRD.IMG", initrd,
                                ALIGN_UP((size_t)initrd_size, PAGE_SIZE))
           : read_file(initrd_path, initrd,
                       ALIGN_UP((size_t)initrd_size, PAGE_SIZE));
  if (rd < 0) {
    notify("Something went wrong while reading initrd - Aborting\n");
    return -1;
  }
  initrd_size = rd;

  if (dump_device_firmwares(initrd_path) < 0) {
    notify(
        "Something went wrong while dumping device firmwares - Continuing\n");
  }

  size_t vram_size;
  if (webui_vram_mb > 0) {
    vram_size = (size_t)webui_vram_mb * 1024 * 1024;
    printf("Using WebUI VRAM setting: %d MiB\n", webui_vram_mb);
  } else {
    char buf_vram[16] = {};
    int ret = find_and_read_file("vram.txt", buf_vram, sizeof(buf_vram) - 1);
    if (ret < 0) {
      printf(
          "File vram.txt not found at default paths - Using static fallback\n");
      vram_size = VRAM_SIZE;
    } else {
      trim_newline(buf_vram);
      vram_size = strtoull(buf_vram, NULL, 16);
      if (vram_size == 0) {
        printf("Seems like the configured vram value is wrong - Using static "
               "fallback\n");
        vram_size = VRAM_SIZE;
      }
    }
  }

  char cmdline[2048] = {};
  int ret = find_and_read_file("cmdline.txt", cmdline, sizeof(cmdline) - 1);
  if (ret < 0) {
    printf("File cmdline.txt not found at default paths - Using static "
           "fallback\n");
    strcpy(cmdline, CMD_LINE);
  } else {
    trim_newline(cmdline);
  }

  /* Regenerate the root label from the selected image so loop-mount matches. */
  if (webui_image[0]) {
    char lbl[32] = {0};
    read_ext4_label(webui_image, lbl, sizeof(lbl));
    if (lbl[0]) {
      /* replace root=LABEL=... in cmdline */
      char *p = strstr(cmdline, "root=LABEL=");
      if (p) {
        char *end = p + strlen("root=LABEL=");
        char *space = strchr(end, ' ');
        char buf[2048];
        size_t pre = (size_t)(p - cmdline);
        snprintf(buf, sizeof(buf), "%.*sroot=LABEL=%s%s", (int)pre, cmdline, lbl,
                 space ? space : "");
        snprintf(cmdline, sizeof(cmdline), "%s", buf);
        printf("Regenerated root label from image: %s\n", lbl);
      }
    }
  }

  /* Append the WebUI boot/install selection (consumed by /init). */
  size_t cl = strlen(cmdline);
  if (webui_image[0] && cl + strlen(webui_image) + 32 < sizeof(cmdline)) {
    cl += (size_t)snprintf(cmdline + cl, sizeof(cmdline) - cl, " ps5.image=%s",
                           webui_image);
  }
  if (webui_target[0] && strcmp(webui_target, "none") &&
      cl + strlen(webui_target) + 32 < sizeof(cmdline)) {
    cl += (size_t)snprintf(cmdline + cl, sizeof(cmdline) - cl, " ps5.target=%s",
                           webui_target);
  }
  if (webui_size_gb > 0 && cl + 32 < sizeof(cmdline)) {
    cl += (size_t)snprintf(cmdline + cl, sizeof(cmdline) - cl,
                           " ps5.size_gb=%d", webui_size_gb);
  }
  if (webui_mode == WEBUI_MODE_INSTALL && cl + 32 < sizeof(cmdline)) {
    cl += (size_t)snprintf(cmdline + cl, sizeof(cmdline) - cl,
                           " ps5.mode=install");
  }

  info->linux_info = kernel_cave_linux_info;
  info->bzimage = kernel_cave_bzImage;
  info->bzimage_size = bzimage_size;
  info->initrd = kernel_cave_bzImage + ALIGN_UP(bzimage_size, PAGE_SIZE);
  info->initrd_size = initrd_size;
  info->vram_size = vram_size;
  info->kit_type = (int)get_kit_type();
  strcpy(info->cmdline, cmdline);

  uint64_t page = alloc_page();
  kwrite(pa_to_dmap(page), info, sizeof(struct linux_info));
  install_page_syscore(kernel_cave_linux_info, page, 0);

  for (int i = 0; i < bzimage_size; i += PAGE_SIZE) {
    install_page_syscore(info->bzimage + i,
                         vtophys_user((uintptr_t)bzimage + i), 0);
  }

  for (int i = 0; i < initrd_size; i += PAGE_SIZE) {
    install_page_syscore(info->initrd + i, vtophys_user((uintptr_t)initrd + i),
                         0);
  }

  return 0;
}
