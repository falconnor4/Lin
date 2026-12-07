/* What the gpu driver found on this machine, kept in the native cache so a later run need not ask again.
   Setting up Vulkan (loading the driver's ICD, enumerating devices) costs tens of milliseconds -- 40 ms for Mesa's
   llvmpipe, measured -- and a program pays it the first time a compiled loop could run as a kernel.  When the only
   device is a software one, the answer is always "the CPU threads" (std/drivers/gpu.c, A SOFTWARE DEVICE), so the
   gpu driver writes what it found to gpu-<key>.txt and std/drivers/fn.c reads it before loading the driver.
   The key covers what decides the answer: the Vulkan loader's ICD manifests (their directories' and files'
   modification times) and the environment variables that choose them, so installing a driver asks again. */
#ifndef LIN_GPUPROBE_H
#define LIN_GPUPROBE_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
static inline uint64_t lin_gpuprobe_mix(uint64_t h, const void *p, size_t n) {
  const unsigned char *c = p; for (size_t i = 0; i < n; i++) { h ^= c[i]; h *= 1099511628211UL; } return h;
}
static inline uint64_t lin_gpuprobe_key(void) {
  uint64_t h = 1469598103934665603UL;
  static const char *envs[] = { "VK_ICD_FILENAMES", "VK_DRIVER_FILES", "VK_ADD_DRIVER_FILES", "XDG_DATA_DIRS", "XDG_CONFIG_DIRS" };
  for (size_t i = 0; i < sizeof envs / sizeof *envs; i++) { const char *e = getenv(envs[i]); if (e) h = lin_gpuprobe_mix(h, e, strlen(e) + 1); }
  static const char *dirs[] = { "/usr/share/vulkan/icd.d", "/usr/local/share/vulkan/icd.d", "/etc/vulkan/icd.d", "/run/opengl-driver/share/vulkan/icd.d" };
  for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++) {
    struct stat st; if (stat(dirs[i], &st)) continue;
    h = lin_gpuprobe_mix(h, dirs[i], strlen(dirs[i])); h = lin_gpuprobe_mix(h, &st.st_mtime, sizeof st.st_mtime);
    DIR *d = opendir(dirs[i]); if (!d) continue;
    for (struct dirent *e; (e = readdir(d)); ) {
      char p[4096]; snprintf(p, sizeof p, "%s/%s", dirs[i], e->d_name);
      if (!stat(p, &st)) { h = lin_gpuprobe_mix(h, e->d_name, strlen(e->d_name)); h = lin_gpuprobe_mix(h, &st.st_mtime, sizeof st.st_mtime); }
    }
    closedir(d);
  }
  return h;
}
static inline void lin_gpuprobe_path(char *out, size_t n, const char *cache_dir) {
  snprintf(out, n, "%s/gpu-%016llx.txt", cache_dir, (unsigned long long)lin_gpuprobe_key());
}
#endif
