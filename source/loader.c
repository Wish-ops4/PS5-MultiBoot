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

/* Read-only diagnostic: list the top-level files of a FAT32 partition. */
static void diag_fat_root(int fd, uint64_t part_off) {
  unsigned char bs[512];
  if (pread(fd, bs, sizeof(bs), (off_t)part_off) != (ssize_t)sizeof(bs))
    return;
  uint16_t bps = (uint16_t)(bs[11] | (bs[12] << 8));
  uint8_t spc = bs[13];
  uint16_t reserved = (uint16_t)(bs[14] | (bs[15] << 8));
  uint8_t nfats = bs[16];
  uint32_t fatsz = (uint32_t)bs[36] | ((uint32_t)bs[37] << 8) |
                   ((uint32_t)bs[38] << 16) | ((uint32_t)bs[39] << 24);
  uint32_t rootclus = (uint32_t)bs[44] | ((uint32_t)bs[45] << 8) |
                      ((uint32_t)bs[46] << 16) | ((uint32_t)bs[47] << 24);
  if (bps == 0 || spc == 0 || rootclus < 2)
    return;
  uint64_t root_sec = reserved + (uint64_t)nfats * fatsz +
                      (uint64_t)(rootclus - 2) * spc;
  unsigned char dir[4096];
  size_t want = (size_t)spc * bps;
  if (want > sizeof(dir))
    want = sizeof(dir);
  if (pread(fd, dir, want, (off_t)(part_off + root_sec * bps)) !=
      (ssize_t)want)
    return;
  int shown = 0;
  for (size_t e = 0; e + 32 <= want && shown < 16; e += 32) {
    if (dir[e] == 0x00)
      break;
    if (dir[e] == 0xE5 || dir[e + 11] == 0x0F || (dir[e + 11] & 0x08))
      continue;
    char name[13];
    int n = 0;
    for (int k = 0; k < 8 && dir[e + k] != ' '; k++)
      name[n++] = (char)dir[e + k];
    if (dir[e + 8] != ' ') {
      name[n++] = '.';
      for (int k = 8; k < 11 && dir[e + k] != ' '; k++)
        name[n++] = (char)dir[e + k];
    }
    name[n] = 0;
    uint32_t size = (uint32_t)dir[e + 28] | ((uint32_t)dir[e + 29] << 8) |
                    ((uint32_t)dir[e + 30] << 16) |
                    ((uint32_t)dir[e + 31] << 24);
    notify("  file %s (%u bytes)\n", name, (unsigned)size);
    shown++;
  }
}

/* Read-only diagnostic: list the GPT partitions of the selected image on the
 * TV, with a guess at each filesystem, so the boot layout is visible. */
static void diag_image_layout(const char *path) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    notify("Diag: cannot open image %s\n", path);
    return;
  }
  unsigned char hdr[512];
  if (pread(fd, hdr, sizeof(hdr), 512) != (ssize_t)sizeof(hdr) ||
      memcmp(hdr, "EFI PART", 8) != 0) {
    notify("Diag: no GPT partition table in image\n");
    close(fd);
    return;
  }
  uint64_t ent_lba = 0;
  uint32_t nent = 0, esz = 0;
  memcpy(&ent_lba, hdr + 72, 8);
  memcpy(&nent, hdr + 80, 4);
  memcpy(&esz, hdr + 84, 4);
  if (esz < 128 || esz > 512)
    esz = 128;
  if (nent > 12)
    nent = 12;
  for (uint32_t i = 0; i < nent; i++) {
    unsigned char ent[512];
    if (pread(fd, ent, esz, (off_t)(ent_lba * 512 + (uint64_t)i * esz)) !=
        (ssize_t)esz)
      break;
    uint64_t first = 0, last = 0;
    memcpy(&first, ent + 32, 8);
    memcpy(&last, ent + 40, 8);
    if (first == 0 && last == 0)
      continue;
    char fs[24] = "unknown";
    unsigned char sb[2048];
    if (pread(fd, sb, sizeof(sb), (off_t)(first * 512)) == (ssize_t)sizeof(sb)) {
      if (memcmp(sb + 82, "FAT32", 5) == 0)
        snprintf(fs, sizeof(fs), "FAT32");
      else if (sb[1024 + 56] == 0x53 && sb[1024 + 57] == 0xEF)
        snprintf(fs, sizeof(fs), "ext4");
    }
    notify("Part %u: start %llu sectors, fs %s\n", (unsigned)(i + 1),
           (unsigned long long)first, fs);
    if (fs[0] == 'F')
      diag_fat_root(fd, first * 512);
  }
  close(fd);
}

int fetch_linux(struct linux_info *info) {
  if (webui_image[0])
    diag_image_layout(webui_image);
  char bzimage_path[256];
  char initrd_path[256];

  long bzimage_size = find_and_get_size_of_file("bzImage", bzimage_path);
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

  int rd = read_file(bzimage_path, bzimage, ALIGN_UP((size_t)bzimage_size, PAGE_SIZE));
  if (rd < 0) {
    notify("Something went wrong while reading bzImage - Aborting\n");
    return -1;
  }
  bzimage_size = rd;

  long initrd_size = find_and_get_size_of_file("initrd.img", initrd_path);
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

  rd = read_file(initrd_path, initrd, ALIGN_UP((size_t)initrd_size, PAGE_SIZE));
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
