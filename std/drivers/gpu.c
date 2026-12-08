/* ============================================================================
 * Lin GPU wavefront driver (Vulkan compute, Shape B)
 * ============================================================================
 * Reduces the two fixed-allocation rules on-device: beta (LAM x APP) and
 * annihilation (DUP x DUP with equal gauges).  Both are, in the core, ONE
 * computation (src/net.c pair_boundary): union the pair's six ports along the
 * wires inside the pair and the rule's correspondence, then join each class's
 * two outside ends, or cut a lone one loose.  The device computes that, for a
 * wave of disjoint redexes at once, from each pair's local shape (one word); the
 * host then performs the joins with the core's own net_link / net_sever and
 * retires the pair, so allocation, erasure and the active list are the core's,
 * never a copy of them.  Commutation (allocating) stays on the base engine.
 *
 * Robustness: every loader entry point NULL-checked, every VkResult checked;
 * on any failure gpu_ready=0 so the base CPU engine takes over transparently.
 * ========================================================================== */
#include "../../src/lin.h"
#include "../runtime/pattern.h"     /* the structural recognisers: what a foldable head IS */
#include <vulkan/vulkan.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <dlfcn.h>
#include <unistd.h>

#define WIRE(n, p) ((n)->wire[(p).node * 3 + (p).port])

static int gpu_ready = 0, pipe_ready = 0, pipe_tried = 0, gpu_load_done = 0;
static VkInstance vk_instance; static VkPhysicalDevice vk_phys;
static VkDevice vk_dev; static VkQueue vk_queue; static uint32_t vk_qfam;
#include "../runtime/gpuprobe.h"
static void *vk_lib; static int vk_soft; static int vk_have64; static uint32_t vk_maxgx, vk_maxgy; static char vk_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];

/* Emit a one-time, NON-SILENT fallback notice: the GPU driver loaded but cannot
   produce a usable on-device reducer, so reduction transparently falls back to
   the base CPU engine.  Keeping the user informed is the point of this guard —
   without it a missing shader, loader or device is a silent no-op (and, until
   now, the missing-shader case could even segfault in gpu_reduce).  The
   `warning:` prefix is the repo convention that test/run_tests.sh strips via
   `grep -v '^warning'`, so a functional fallback still passes the suite. */
static int gpu_warned = 0;
static const char *vk_why;   /* why the net reducer is off, said when it is first asked to reduce (gpu_claim): a program
                                that only runs kernels (see KERNELS) loads this driver too, and must hear nothing */
static void gpu_warn(const char *why) {
  if (!vk_why) vk_why = why;
  if (!gpu_load_done) return;
  if (gpu_warned) return;
  gpu_warned = 1;
  /* Informational diagnostic to stderr (never stdout): the value-output stream
     a test harness reads (test/run_tests.sh captures stdout only) must stay
     clean even though gpu.so is dlopen'd mid-expression by set_driver. */
  fprintf(stderr, "warning: GPU driver is unavailable (%s) - reducing on the base CPU engine\n", why);
}

static struct Buf { VkBuffer b; VkDeviceMemory m; VkDeviceSize sz; void *map; }
  r_in, r_out;   /* the reducer's buffers: a word per redex in, six op words out */

#define LOAD(fn) p_##fn = (PFN_##fn)dlsym(vk_lib, #fn)
static PFN_vkGetPhysicalDeviceMemoryProperties p_vkPMemProps;
static PFN_vkCreateInstance p_vkCreateInstance;
static PFN_vkEnumeratePhysicalDevices p_vkEnumeratePhysicalDevices;
static PFN_vkGetPhysicalDeviceProperties p_vkGetPhysicalDeviceProperties;
static PFN_vkGetPhysicalDeviceQueueFamilyProperties p_vkGetPhysicalDeviceQueueFamilyProperties;
static PFN_vkCreateDevice p_vkCreateDevice;
static PFN_vkGetDeviceQueue p_vkGetDeviceQueue;
static PFN_vkCreateShaderModule p_vkCreateShaderModule;
static PFN_vkCreateDescriptorSetLayout p_vkCreateDescriptorSetLayout;
static PFN_vkCreatePipelineLayout p_vkCreatePipelineLayout;
static PFN_vkCreateComputePipelines p_vkCreateComputePipelines;
static PFN_vkCreateDescriptorPool p_vkCreateDescriptorPool;
static PFN_vkAllocateDescriptorSets p_vkAllocateDescriptorSets;
static PFN_vkUpdateDescriptorSets p_vkUpdateDescriptorSets;
static PFN_vkCreateCommandPool p_vkCreateCommandPool;
static PFN_vkAllocateCommandBuffers p_vkAllocateCommandBuffers;
static PFN_vkBeginCommandBuffer p_vkBeginCommandBuffer;
static PFN_vkCmdBindPipeline p_vkCmdBindPipeline;
static PFN_vkCmdBindDescriptorSets p_vkCmdBindDescriptorSets;
static PFN_vkCmdPushConstants p_vkCmdPushConstants;
static PFN_vkCmdDispatch p_vkCmdDispatch;
static PFN_vkEndCommandBuffer p_vkEndCommandBuffer;
static PFN_vkQueueSubmit p_vkQueueSubmit;
static PFN_vkQueueWaitIdle p_vkQueueWaitIdle;
static PFN_vkCreateBuffer p_vkCreateBuffer;
static PFN_vkGetBufferMemoryRequirements p_vkGetBufferMemoryRequirements;
static PFN_vkAllocateMemory p_vkAllocateMemory;
static PFN_vkBindBufferMemory p_vkBindBufferMemory;
static PFN_vkMapMemory p_vkMapMemory;
static PFN_vkDestroyBuffer p_vkDestroyBuffer; static PFN_vkFreeMemory p_vkFreeMemory; static PFN_vkCmdPipelineBarrier p_vkCmdPipelineBarrier;
static PFN_vkCreateFence p_vkCreateFence; static PFN_vkWaitForFences p_vkWaitForFences; static PFN_vkResetFences p_vkResetFences;
static int vk_devok;

static int g_mem_type = -1;
static int mem_type_for(uint32_t bits) {
  /* validity of a cached type depends on THIS buffer's memoryTypeBits */
  if (g_mem_type >= 0 && (bits & (1u << g_mem_type))) return g_mem_type;
  g_mem_type = -1;
  VkPhysicalDeviceMemoryProperties mp; p_vkPMemProps(vk_phys, &mp);
  VkMemoryPropertyFlags need = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & need) == need) { g_mem_type = (int)i; return g_mem_type; }
  return -1;
}

static int buf_alloc(struct Buf *g, VkDeviceSize sz) {
  g->sz = sz;
  VkBufferCreateInfo bi = {0}; bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  bi.size = sz; bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  if (p_vkCreateBuffer(vk_dev, &bi, NULL, &g->b) != VK_SUCCESS || !g->b) return 0;
  VkMemoryRequirements mr; p_vkGetBufferMemoryRequirements(vk_dev, g->b, &mr);
  int mt = mem_type_for(mr.memoryTypeBits); if (mt < 0) return 0;
  VkMemoryAllocateInfo ai = {0}; ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  ai.allocationSize = mr.size; ai.memoryTypeIndex = (uint32_t)mt;
  if (p_vkAllocateMemory(vk_dev, &ai, NULL, &g->m) != VK_SUCCESS) return 0;
  p_vkBindBufferMemory(vk_dev, g->b, g->m, 0);
  return p_vkMapMemory(vk_dev, g->m, 0, sz, 0, &g->map) == VK_SUCCESS;
}



__attribute__((constructor))
static void vk_init(void) {
  vk_lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_GLOBAL);
  if (!vk_lib) vk_lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_GLOBAL);
  if (!vk_lib) { gpu_warn("Vulkan loader (libvulkan.so) not found"); return; }
  LOAD(vkCreateInstance); LOAD(vkEnumeratePhysicalDevices);
  LOAD(vkGetPhysicalDeviceProperties); LOAD(vkGetPhysicalDeviceQueueFamilyProperties);
  LOAD(vkCreateDevice); LOAD(vkGetDeviceQueue);
  p_vkPMemProps = dlsym(vk_lib, "vkGetPhysicalDeviceMemoryProperties");
  if (!p_vkCreateInstance || !p_vkEnumeratePhysicalDevices || !p_vkCreateDevice || !p_vkGetDeviceQueue || !p_vkPMemProps) {
    gpu_warn("Vulkan loader missing required entry points"); return;
  }

  VkInstanceCreateInfo ii = {0}; ii.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  if (p_vkCreateInstance(&ii, NULL, &vk_instance) != VK_SUCCESS || !vk_instance) {
    gpu_warn("Vulkan instance creation failed (no ICD / driver?)"); return;
  }

  uint32_t ndef = 0;
  if (p_vkEnumeratePhysicalDevices(vk_instance, &ndef, NULL) != VK_SUCCESS || !ndef) {
    gpu_warn("no Vulkan physical devices enumerated"); return;
  }
  VkPhysicalDevice *devs = malloc(sizeof(VkPhysicalDevice) * ndef);
  if (!devs) return;
  if (p_vkEnumeratePhysicalDevices(vk_instance, &ndef, devs) != VK_SUCCESS) { free(devs); gpu_warn("Vulkan device enumeration failed"); return; }

  for (uint32_t i = 0; i < ndef; i++) {
    uint32_t nq = 0;
    p_vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &nq, NULL);
    VkQueueFamilyProperties *q = calloc(nq ? nq : 1, sizeof(*q));
    if (!q) break;
    p_vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &nq, q);
    for (uint32_t j = 0; j < nq; j++) {
      if (!(q[j].queueFlags & VK_QUEUE_COMPUTE_BIT)) continue;
      vk_phys = devs[i]; vk_qfam = j;
      float prio = 1.0f;
      VkDeviceQueueCreateInfo qi = {0}; qi.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
      qi.queueFamilyIndex = j; qi.queueCount = 1; qi.pQueuePriorities = &prio;
      VkDeviceCreateInfo di = {0}; di.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
      di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi;
      VkPhysicalDeviceFeatures have = {0}, want = {0};   /* (the kernels' words are 64-bit integers and doubles) */
      PFN_vkGetPhysicalDeviceFeatures gf = (PFN_vkGetPhysicalDeviceFeatures)dlsym(vk_lib, "vkGetPhysicalDeviceFeatures");
      if (gf) gf(vk_phys, &have);
      want.shaderInt64 = have.shaderInt64; want.shaderFloat64 = have.shaderFloat64; vk_have64 = have.shaderInt64 && have.shaderFloat64;
      di.pEnabledFeatures = &want;
      if (p_vkGetPhysicalDeviceProperties) { VkPhysicalDeviceProperties pr; p_vkGetPhysicalDeviceProperties(vk_phys, &pr); vk_maxgx = pr.limits.maxComputeWorkGroupCount[0]; vk_maxgy = pr.limits.maxComputeWorkGroupCount[1]; snprintf(vk_name, sizeof vk_name, "%s", pr.deviceName); vk_soft = pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU; }
      if (p_vkCreateDevice(vk_phys, &di, NULL, &vk_dev) != VK_SUCCESS || !vk_dev) break;
      p_vkGetDeviceQueue(vk_dev, j, 0, &vk_queue);
      if (getenv("LIN_GPU_DEVICE")) gpu_ready = 1;      /* opt in: a wave costs a round trip to the device */
      else { gpu_ready = 0; gpu_warn("the net reducer is opt-in: set LIN_GPU_DEVICE=1"); }
      free(q); free(devs);
      goto device_ok;
    }
    free(q);
  }
  free(devs);
  gpu_warn("no Vulkan device with a compute queue found");
  return;
device_ok:
  LOAD(vkCreateShaderModule); LOAD(vkCreateDescriptorSetLayout); LOAD(vkCreatePipelineLayout);
  LOAD(vkCreateComputePipelines); LOAD(vkCreateDescriptorPool); LOAD(vkAllocateDescriptorSets);
  LOAD(vkUpdateDescriptorSets); LOAD(vkCreateCommandPool); LOAD(vkAllocateCommandBuffers);
  LOAD(vkBeginCommandBuffer); LOAD(vkCmdBindPipeline); LOAD(vkCmdBindDescriptorSets);
  LOAD(vkCmdPushConstants); LOAD(vkCmdDispatch); LOAD(vkEndCommandBuffer);
  LOAD(vkQueueSubmit); LOAD(vkQueueWaitIdle); LOAD(vkCreateBuffer);
  LOAD(vkGetBufferMemoryRequirements); LOAD(vkAllocateMemory); LOAD(vkBindBufferMemory); LOAD(vkMapMemory);
  if (getenv("LIN_GPU_DEBUG")) { fprintf(stderr, "[gpu] device ready\n"); }
  { /* (what was found, for the next run: std/runtime/gpuprobe.h.  Written beside its name and renamed into place.
       k_cache_dir is defined below) */
    extern const char *lin_gpu_cache_dir(void);
    char pp[4400], tmp[4500]; lin_gpuprobe_path(pp, sizeof pp, lin_gpu_cache_dir()); snprintf(tmp, sizeof tmp, "%s.%d", pp, (int)getpid());
    FILE *pf = fopen(tmp, "w"); if (pf) { fprintf(pf, "%s %s\n", vk_soft ? "soft" : "hard", vk_name); fclose(pf); rename(tmp, pp); } }

  LOAD(vkDestroyBuffer); LOAD(vkFreeMemory); LOAD(vkCmdPipelineBarrier); LOAD(vkCreateFence); LOAD(vkWaitForFences); LOAD(vkResetFences);
  vk_devok = 1;
  /* The reducer's pipeline is built when it is first asked to reduce (gpu_claim): its shader is compiled by
     glslangValidator, which a program that only runs kernels, or none, should not wait for at load. */
}

/* ============================================================================
 * KERNELS: a compiled loop's steps, run on the device (std/drivers/fn.c, THE GPU).
 * ============================================================================
 * fn writes a loop's per-state function as GLSL -- the program's own Lin, translated -- and hands this driver the
 * states (n rows of na words) to run it on.  The source is compiled once to SPIR-V by glslangValidator and kept
 * in the native cache under its hash; its pipeline is kept for the run.  A vector argument (a flat vector the loop
 * reads, the same one in every row) is laid out once in a third buffer, as [len, elements...], and the row's word
 * becomes its offset there.  Any failure answers 0, and the loop computes on the CPU what it would have: the
 * device is a way of computing the same thing faster, never a requirement. */
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <pthread.h>
typedef struct { uint64_t key; VkPipeline pipe; int bad; } Kern;
static Kern *kerns; static int nkern, ckern;
static VkDescriptorSetLayout k_dsl; static VkPipelineLayout k_pl; static VkDescriptorPool k_dp; static VkDescriptorSet k_ds;
static VkCommandPool k_cp; static VkCommandBuffer k_cb; static VkFence k_fence;
static struct Buf k_st, k_out, k_vec;
static int k_state;   /* 0 not yet, 1 ready, 2 not available */
static int k_dbg(void) { static int d = -1; if (d < 0) d = getenv("LIN_GPU_DEBUG") != NULL; return d; }
static void buf_free(struct Buf *g) {
  if (g->b) p_vkDestroyBuffer(vk_dev, g->b, NULL);
  if (g->m) p_vkFreeMemory(vk_dev, g->m, NULL);
  memset(g, 0, sizeof *g);
}
static int buf_need(struct Buf *g, VkDeviceSize sz) {           /* at least sz bytes, doubling */
  if (g->b && g->sz >= sz) return 1;
  VkDeviceSize c = g->sz ? g->sz : 4096; while (c < sz) c *= 2;
  buf_free(g);
  return buf_alloc(g, c);
}
static int k_init(void) {
  if (k_state) return k_state == 1;
  k_state = 2;
  if (!vk_devok) { if (k_dbg()) fprintf(stderr, "[gpu] kernels off: %s\n", vk_why ? vk_why : "no device"); return 0; }
  if (!vk_have64) { if (k_dbg()) fprintf(stderr, "[gpu] kernels off: the device has no 64-bit integers or doubles in shaders\n"); return 0; }
  /* A SOFTWARE DEVICE (Mesa's llvmpipe, say) runs a kernel on the same cores the CPU threads would, after a copy in
     and out and a dispatch: never faster.  Measured on bench/words.lin, 17 ms on one CPU thread and 80 ms on four with
     the kernel on llvmpipe.  So it is used only when asked for: LIN_GPU=1 (the tests do, to run the device path where
     no other device is). */
  if (vk_soft) { const char *e = getenv("LIN_GPU"); if (!(e && e[0] == '1')) { if (k_dbg()) fprintf(stderr, "[gpu] kernels off: %s is a software device, slower than the CPU threads (LIN_GPU=1 uses it)\n", vk_name); return 0; } }
  VkDescriptorSetLayoutBinding binds[3];
  for (int i = 0; i < 3; i++) binds[i] = (VkDescriptorSetLayoutBinding){ (uint32_t)i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
  VkDescriptorSetLayoutCreateInfo dli = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = binds };
  if (p_vkCreateDescriptorSetLayout(vk_dev, &dli, NULL, &k_dsl) != VK_SUCCESS) return 0;
  VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 2 * sizeof(uint32_t) };
  VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &k_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
  if (p_vkCreatePipelineLayout(vk_dev, &pli, NULL, &k_pl) != VK_SUCCESS) return 0;
  VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 };
  VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &dps };
  if (p_vkCreateDescriptorPool(vk_dev, &dpi, NULL, &k_dp) != VK_SUCCESS) return 0;
  VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = k_dp, .descriptorSetCount = 1, .pSetLayouts = &k_dsl };
  if (p_vkAllocateDescriptorSets(vk_dev, &dai, &k_ds) != VK_SUCCESS) return 0;
  VkCommandPoolCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = vk_qfam };
  if (p_vkCreateCommandPool(vk_dev, &cpi, NULL, &k_cp) != VK_SUCCESS) return 0;
  VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = k_cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
  if (p_vkAllocateCommandBuffers(vk_dev, &cai, &k_cb) != VK_SUCCESS) return 0;
  VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
  if (!p_vkCreateFence || p_vkCreateFence(vk_dev, &fi, NULL, &k_fence) != VK_SUCCESS) return 0;
  if (k_dbg()) fprintf(stderr, "[gpu] kernels run on %s\n", vk_name);
  k_state = 1; return 1;
}
static const char *k_cache_dir(void) {
  static char dir[4096];
  if (dir[0]) return dir;
  const char *env = getenv("LIN_NATIVE_CACHE"), *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
  if (env && env[0]) snprintf(dir, sizeof dir, "%s", env);
  else if (xdg && xdg[0]) snprintf(dir, sizeof dir, "%s/lin/native", xdg);
  else if (home && home[0]) snprintf(dir, sizeof dir, "%s/.cache/lin/native", home);
  else snprintf(dir, sizeof dir, "/tmp/lin-native-%u", (unsigned)getuid());
  size_t L = strlen(dir) + 1; char p[L]; memcpy(p, dir, L);   /* (made, a component at a time) */
  for (char *c = p + 1; *c; c++) if (*c == '/') { *c = 0; mkdir(p, 0755); *c = '/'; }
  mkdir(p, 0755);
  return dir;
}
const char *lin_gpu_cache_dir(void) { return k_cache_dir(); }
static uint32_t *k_spirv(const char *src, uint64_t key, size_t *nbytes) {   /* the SPIR-V for src: the cache's, or compiled now */
  const char *dir = k_cache_dir();
  size_t L = strlen(dir) + 64; char spv[L], comp[L], tmp[L];
  snprintf(spv, L, "%s/gk-%016llx.spv", dir, (unsigned long long)key);
  snprintf(comp, L, "%s/gk-%016llx.comp", dir, (unsigned long long)key);
  snprintf(tmp, L, "%s/gk-%016llx.%d.spv", dir, (unsigned long long)key, (int)getpid());
  FILE *f = fopen(spv, "rb");
  if (!f) {
    FILE *c = fopen(comp, "w"); if (!c) return NULL;
    fputs(src, c); fclose(c);
    const char *gl = getenv("LIN_GLSLANG"); if (!gl || !gl[0]) gl = "glslangValidator";
    pid_t pid = fork();
    if (pid == 0) {
      if (!k_dbg()) { int nul = open("/dev/null", O_WRONLY); if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); } }
      else dup2(2, 1);                                  /* (its chatter is a diagnostic: never the program's output) */
      execlp(gl, gl, "-V", "--target-env", "vulkan1.1", "-o", tmp, comp, (char *)NULL); _exit(127);
    }
    int stt = 0; if (pid < 0 || waitpid(pid, &stt, 0) < 0 || !WIFEXITED(stt) || WEXITSTATUS(stt)) {
      if (k_dbg()) fprintf(stderr, "[gpu] %s could not compile %s (status %d): the loop runs on the CPU\n", gl, comp, WIFEXITED(stt) ? WEXITSTATUS(stt) : -1);
      unlink(tmp); return NULL;
    }
    if (rename(tmp, spv)) return NULL;
    f = fopen(spv, "rb"); if (!f) return NULL;
  }
  fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
  uint32_t *w = sz > 0 ? malloc((size_t)sz) : NULL;
  if (!w || fread(w, 1, (size_t)sz, f) != (size_t)sz) { free(w); fclose(f); return NULL; }
  fclose(f); *nbytes = (size_t)sz; return w;
}
static VkPipeline k_pipeline(const char *src, uint64_t key) {
  for (int i = 0; i < nkern; i++) if (kerns[i].key == key) return kerns[i].bad ? VK_NULL_HANDLE : kerns[i].pipe;
  if (nkern == ckern) kerns = realloc(kerns, sizeof *kerns * (size_t)(ckern = ckern ? ckern * 2 : 8));
  Kern *k = &kerns[nkern++]; k->key = key; k->pipe = VK_NULL_HANDLE; k->bad = 1;
  size_t nb = 0; uint32_t *code = k_spirv(src, key, &nb);
  if (!code) return VK_NULL_HANDLE;
  VkShaderModuleCreateInfo smi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nb, .pCode = code };
  VkShaderModule sm; VkResult r = p_vkCreateShaderModule(vk_dev, &smi, NULL, &sm); free(code);
  if (r != VK_SUCCESS) return VK_NULL_HANDLE;
  VkComputePipelineCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = k_pl,
    .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" } };
  if (p_vkCreateComputePipelines(vk_dev, VK_NULL_HANDLE, 1, &cpi, NULL, &k->pipe) != VK_SUCCESS) { k->pipe = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
  k->bad = 0; return k->pipe;
}
static pthread_mutex_t k_mu = PTHREAD_MUTEX_INITIALIZER;
/* st: n rows of na words (na may be 0: every input is in the header); hd: nh words every row shares, which go first
   in the vectors' buffer (vec[1..nh]), the vectors after them */
int lin_gpu_kernel(const char *src, uint64_t key, int64_t n, int na, const int64_t *st, const unsigned char *vecs, int64_t *out, const int64_t *hd, int nh) {
  pthread_mutex_lock(&k_mu);
  int ok = 0;
  if (n <= 0 || na < 0 || nh < 0 || !k_init()) goto done;
  /* the vectors: one per argument that is one, the same in every row (else not this kernel's: 0) */
  int64_t vw = 1 + nh;                                          /* (word 0 is unused: no offset is 0) */
  for (int j = 0; j < na; j++) if (vecs[j]) {
    for (int64_t i = 1; i < n; i++) if (st[i * na + j] != st[j]) goto done;
    vw += ((const int64_t *)st[j])[0] + 1;
  }
  /* (a kernel indexes its buffers with 32-bit words: a larger dispatch is the CPU's) */
  if ((uint64_t)n * (uint64_t)na >= (1ull << 31) || (uint64_t)vw >= (1ull << 31) || (uint64_t)n >= (1ull << 31)) goto done;
  VkPipeline pipe = k_pipeline(src, key);
  if (!pipe) goto done;
  if (!buf_need(&k_st, (VkDeviceSize)(n * na + 1) * 8) || !buf_need(&k_out, (VkDeviceSize)n * 8) || !buf_need(&k_vec, (VkDeviceSize)vw * 8)) goto done;
  int64_t *S = k_st.map, *Vv = k_vec.map, at = 1 + nh;
  if (na) memcpy(S, st, (size_t)(n * na) * 8);
  Vv[0] = 0;
  if (nh) memcpy(Vv + 1, hd, (size_t)nh * 8);
  for (int j = 0; j < na; j++) if (vecs[j]) {
    const int64_t *v = (const int64_t *)st[j]; int64_t len = v[0];
    Vv[at] = len; memcpy(&Vv[at + 1], v + 2, (size_t)len * 8);
    for (int64_t i = 0; i < n; i++) S[i * na + j] = at;
    at += len + 1;
  }
  VkDescriptorBufferInfo dbi[3] = { { k_st.b, 0, VK_WHOLE_SIZE }, { k_out.b, 0, VK_WHOLE_SIZE }, { k_vec.b, 0, VK_WHOLE_SIZE } };
  VkWriteDescriptorSet wds[3];
  for (int i = 0; i < 3; i++) wds[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = k_ds, .dstBinding = (uint32_t)i,
    .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[i] };
  p_vkUpdateDescriptorSets(vk_dev, 3, wds, 0, NULL);
  uint64_t groups = ((uint64_t)n + 63) / 64, gx = groups < vk_maxgx ? groups : vk_maxgx, gy = (groups + gx - 1) / gx;
  if (gy > vk_maxgy) goto done;
  uint32_t pc[2] = { (uint32_t)n, (uint32_t)(gx * 64) };
  VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
  if (p_vkBeginCommandBuffer(k_cb, &bi) != VK_SUCCESS) goto done;
  p_vkCmdBindPipeline(k_cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
  p_vkCmdBindDescriptorSets(k_cb, VK_PIPELINE_BIND_POINT_COMPUTE, k_pl, 0, 1, &k_ds, 0, NULL);
  p_vkCmdPushConstants(k_cb, k_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
  p_vkCmdDispatch(k_cb, (uint32_t)gx, (uint32_t)gy, 1);
  VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
  p_vkCmdPipelineBarrier(k_cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
  if (p_vkEndCommandBuffer(k_cb) != VK_SUCCESS) goto done;
  VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &k_cb };
  p_vkResetFences(vk_dev, 1, &k_fence);
  if (p_vkQueueSubmit(vk_queue, 1, &si, k_fence) != VK_SUCCESS) goto done;
  if (p_vkWaitForFences(vk_dev, 1, &k_fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) goto done;
  memcpy(out, k_out.map, (size_t)n * 8);
  if (k_dbg()) fprintf(stderr, "[gpu] kernel %016llx: %lld states\n", (unsigned long long)key, (long long)n);
  ok = 1;
done:
  pthread_mutex_unlock(&k_mu);
  return ok;
}

/* ============================================================================
 * THE NET REDUCER: a wave of beta / annihilation redexes, their boundaries computed on the device.
 * ============================================================================
 * A redex is handed to the device as ONE word, its pair's local shape: for each of the six ports
 * (n1.0..2, n2.0..2 as 0..5) three bits saying where its wire goes -- 0..5, another port of the pair;
 * 6, outside it; 7, nowhere (an unused binder) -- and bit 18 the rule (0 beta: n1.1~n2.2, n1.2~n2.1;
 * 1 annihilation: n1.1~n2.1, n1.2~n2.2).  The kernel runs pair_boundary's union-find on it and answers,
 * in the order the core visits the classes, up to six ops: SEVER j (a class with one outside end, at
 * port j) or LINK j j' (a class with two).  The host performs them with net_sever / net_link on the
 * live net -- exactly the calls net_interact makes -- and retires the pair.  The redexes a wave sends
 * share no node, and none is wired to another's pair, so no op of one can touch a port another reads. */
#define R_SEVER 1u
#define R_LINK  2u
static const char r_src[] =
  "#version 450\n"
  "layout(local_size_x = 64) in;\n"
  "layout(std430, binding = 0) readonly buffer In { uint inw[]; };\n"
  "layout(std430, binding = 1) writeonly buffer Out { uint outw[]; };\n"
  "layout(push_constant) uniform PC { uint count; uint stride; } pc;\n"
  "uint u[6];\n"
  "uint pfind(uint x) { while (u[x] != x) { u[x] = u[u[x]]; x = u[x]; } return x; }\n"
  "void punion(uint a, uint b) { a = pfind(a); b = pfind(b); if (a != b) u[b] = a; }\n"
  "void main() {\n"
  "  uint r = gl_GlobalInvocationID.y * pc.stride + gl_GlobalInvocationID.x;\n"
  "  if (r >= pc.count) return;\n"
  "  uint w = inw[r];\n"
  "  for (uint i = 0u; i < 6u; i++) u[i] = i;\n"
  "  for (uint i = 0u; i < 6u; i++) { uint t = (w >> (3u * i)) & 7u; if (t < 6u) punion(i, t); }\n"
  "  if (((w >> (6u * 3u)) & 1u) == 0u) { punion(1u, 5u); punion(2u, 4u); } else { punion(1u, 4u); punion(2u, 5u); }\n"
  "  uint k = 0u;\n"
  "  for (uint i = 0u; i < 6u; i++) {\n"
  "    if (pfind(i) != i) continue;\n"
  "    uint e0 = 0u, e1 = 0u, ne = 0u;\n"
  "    for (uint j = 0u; j < 6u; j++) {\n"
  "      if (pfind(j) != i || ((w >> (3u * j)) & 7u) != 6u) continue;\n"
  "      if (ne == 0u) e0 = j; else if (ne == 1u) e1 = j;\n"
  "      ne++;\n"
  "    }\n"
  "    if (ne == 1u) outw[r * 6u + k++] = (1u << 8) | (e0 << 4);\n"
  "    else if (ne == 2u) outw[r * 6u + k++] = (2u << 8) | (e0 << 4) | e1;\n"
  "  }\n"
  "  for (; k < 6u; k++) outw[r * 6u + k] = 0u;\n"
  "}\n";

/* The same computation on the host: what LIN_GPU_SELFTEST compares the device's answer with. */
static int r_find(int *u, int x) { while (u[x] != x) { u[x] = u[u[x]]; x = u[x]; } return x; }
static void r_union(int *u, int a, int b) { a = r_find(u, a); b = r_find(u, b); if (a != b) u[b] = a; }
static void r_ops(uint32_t w, uint32_t *out) {
  int u[6], k = 0;
  for (int i = 0; i < 6; i++) u[i] = i;
  for (int i = 0; i < 6; i++) { uint32_t t = (w >> (3 * i)) & 7u; if (t < 6) r_union(u, i, (int)t); }
  if (!((w >> (6 * 3)) & 1u)) { r_union(u, 1, 5); r_union(u, 2, 4); } else { r_union(u, 1, 4); r_union(u, 2, 5); }
  for (int i = 0; i < 6; i++) {
    if (r_find(u, i) != i) continue;
    uint32_t e0 = 0, e1 = 0, ne = 0;
    for (int j = 0; j < 6; j++) {
      if (r_find(u, j) != i || ((w >> (3 * j)) & 7u) != 6u) continue;
      if (ne == 0) e0 = (uint32_t)j; else if (ne == 1) e1 = (uint32_t)j;
      ne++;
    }
    if (ne == 1) out[k++] = (R_SEVER << 8) | (e0 << 4);
    else if (ne == 2) out[k++] = (R_LINK << 8) | (e0 << 4) | e1;
  }
  for (; k < 6; k++) out[k] = 0;
}

static VkDescriptorSetLayout r_dsl; static VkPipelineLayout r_pl; static VkPipeline r_pipe;
static VkDescriptorPool r_dp; static VkDescriptorSet r_ds; static VkCommandPool r_cp; static VkCommandBuffer r_cb; static VkFence r_fence;

static uint64_t r_hash(const char *s) { uint64_t h = 1469598103934665603ull; for (; *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ull; return h; }

/* Build the reducer's pipeline, once.  Any failure leaves pipe_ready 0 and says why: the base engine reduces. */
static void build_pipeline(void) {
  pipe_tried = 1;
  if (!vk_devok) return;
  const char *why = "Vulkan compute pipeline could not be built";
  VkDescriptorSetLayoutBinding binds[2];
  for (int i = 0; i < 2; i++) binds[i] = (VkDescriptorSetLayoutBinding){ (uint32_t)i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
  VkDescriptorSetLayoutCreateInfo dli = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = binds };
  if (p_vkCreateDescriptorSetLayout(vk_dev, &dli, NULL, &r_dsl) != VK_SUCCESS) goto fail;
  VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 2 * sizeof(uint32_t) };
  VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &r_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
  if (p_vkCreatePipelineLayout(vk_dev, &pli, NULL, &r_pl) != VK_SUCCESS) goto fail;
  size_t nb = 0; uint32_t *code = k_spirv(r_src, r_hash(r_src), &nb);
  if (!code) { why = "the reducer's shader could not be compiled (is glslangValidator on PATH?)"; goto fail; }
  VkShaderModuleCreateInfo smi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nb, .pCode = code };
  VkShaderModule sm; VkResult res = p_vkCreateShaderModule(vk_dev, &smi, NULL, &sm); free(code);
  if (res != VK_SUCCESS) goto fail;
  VkComputePipelineCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = r_pl,
    .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" } };
  if (p_vkCreateComputePipelines(vk_dev, VK_NULL_HANDLE, 1, &cpi, NULL, &r_pipe) != VK_SUCCESS) goto fail;
  VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 };
  VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &dps };
  if (p_vkCreateDescriptorPool(vk_dev, &dpi, NULL, &r_dp) != VK_SUCCESS) goto fail;
  VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = r_dp, .descriptorSetCount = 1, .pSetLayouts = &r_dsl };
  if (p_vkAllocateDescriptorSets(vk_dev, &dai, &r_ds) != VK_SUCCESS) goto fail;
  VkCommandPoolCreateInfo cpo = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = vk_qfam };
  if (p_vkCreateCommandPool(vk_dev, &cpo, NULL, &r_cp) != VK_SUCCESS) goto fail;
  VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = r_cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
  if (p_vkAllocateCommandBuffers(vk_dev, &cai, &r_cb) != VK_SUCCESS) goto fail;
  VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
  if (!p_vkCreateFence || p_vkCreateFence(vk_dev, &fi, NULL, &r_fence) != VK_SUCCESS) goto fail;
  pipe_ready = 1;
  if (k_dbg()) fprintf(stderr, "[gpu] net reducer runs on %s\n", vk_name);
  return;
fail:
  pipe_ready = 0;
  gpu_warn(why);
}

/* Run the kernel on ng words in r_in; the ops land in r_out.  0 if the device could not. */
static int r_dispatch(uint32_t ng) {
  VkDescriptorBufferInfo dbi[2] = { { r_in.b, 0, VK_WHOLE_SIZE }, { r_out.b, 0, VK_WHOLE_SIZE } };
  VkWriteDescriptorSet wds[2];
  for (int i = 0; i < 2; i++) wds[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = r_ds, .dstBinding = (uint32_t)i,
    .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[i] };
  p_vkUpdateDescriptorSets(vk_dev, 2, wds, 0, NULL);
  uint32_t groups = (ng + 63) / 64, gx = groups < vk_maxgx ? groups : vk_maxgx, gy = (groups + gx - 1) / gx;
  if (gy > vk_maxgy) return 0;
  uint32_t pc[2] = { ng, gx * 64 };
  VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
  if (p_vkBeginCommandBuffer(r_cb, &bi) != VK_SUCCESS) return 0;
  p_vkCmdBindPipeline(r_cb, VK_PIPELINE_BIND_POINT_COMPUTE, r_pipe);
  p_vkCmdBindDescriptorSets(r_cb, VK_PIPELINE_BIND_POINT_COMPUTE, r_pl, 0, 1, &r_ds, 0, NULL);
  p_vkCmdPushConstants(r_cb, r_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
  p_vkCmdDispatch(r_cb, gx, gy, 1);
  VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
  p_vkCmdPipelineBarrier(r_cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
  if (p_vkEndCommandBuffer(r_cb) != VK_SUCCESS) return 0;
  VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &r_cb };
  p_vkResetFences(vk_dev, 1, &r_fence);
  if (p_vkQueueSubmit(vk_queue, 1, &si, r_fence) != VK_SUCCESS) return 0;
  return p_vkWaitForFences(vk_dev, 1, &r_fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
}

/* A HEAD THE HOST FOLDS: an `_op` head or an `_ffi` closure.  A net carries no label, so the SHAPE
   is the whole of what says which head this is -- the same pair of tests the fold drivers make,
   because this driver has to agree with them about which redexes are theirs.  PURE: `claim` runs
   before any slice exists and must not touch the net. */
static int gpu_foldable_head(const Net *n, int node) {
  LinMatch m;
  if (node < 0 || node >= n->nn || n->dead[node] || n->tag[node] != LAM) return 0;
  if (lin_pat_match((Net *)n, (Port){node, 0}, lin_pat_enc_ffi, LIN_PAT_BUDGET_FOR(n), &m)) return 1;
  return lin_pat_op_head(n, (Port){node, 0}, NULL);
}

/* claim: a fixed-allocation redex (beta, inline-scope annihilate).  Commute /
   heap-scope annihilate / `_ffi` closures are NOT claimed (SIMD claims `_ffi`
   at higher priority; commute is the base engine's). */
static int gpu_claim(const Net *n, Port p1, Port p2) {
  /* A usable device AND a built compute pipeline are both required to handle a
     redex; with either absent we are a pure no-op and the base engine owns the
     wave.  Checking pipe_ready here (not just gpu_ready) prevents claiming a
     redex the driver then cannot dispatch because the shader/pipeline failed. */
  if (gpu_ready && !pipe_tried) build_pipeline();
  if (!gpu_ready || !pipe_ready) { if (!gpu_load_done) { gpu_load_done = 1; gpu_warn(vk_why ? vk_why : "the device could not be set up"); } return 0; }
  if (p1.node < 0 || p2.node < 0 || n->dead[p1.node] || n->dead[p2.node]) return 0;
  /* principal-port validity (mirrors lin_reduce_wave_parallel) */
  if (p1.port || p2.port) return 0;
  if (WIRE(n,p1).node != p2.node || WIRE(n,p1).port != p2.port) return 0;
  if (WIRE(n,p2).node != p1.node || WIRE(n,p2).port != p1.port) return 0;
  int t1 = n->tag[p1.node], t2 = n->tag[p2.node];
  if (t1 > t2) { int t = t1; t1 = t2; t2 = t; Port p = p1; p1 = p2; p2 = p; }
  if (t1 == LAM && t2 == APP) {
    /* The device's beta (THE NET REDUCER, above) ONLY rewires wires — it
       does not fold.  So a LAM x APP redex whose head OR whose applied argument
       is a foldable saturated `_op`/`_ffi` closure must NOT be claimed: the fold
       PRE-EMPTOR (std/drivers/arith.so, priority 5 — ahead of every strategy)
       folds those, including the β-argument edge, into a concrete value, and
       claiming such a redex on-device would beta-reduce instead, leaving a
       different net than the host — the per-wave differential mismatch observed
       under gpu.  Hand them to the pre-emptor. */
    if (gpu_foldable_head(n, p1.node)) return 0;       /* head is a foldable closure */
    /* argument `aa` = APP port 2; a foldable closure argument is eagerly folded
       inside the host's beta (fold_arg), which the kernel cannot replicate */
    Port aa = WIRE(n, ((Port){p2.node, 2}));
    if (aa.node >= 0 && aa.node < n->nn && !n->dead[aa.node]) {
      if (n->tag[aa.node] == LAM) {
        if (gpu_foldable_head(n, aa.node)) return 0;
      } else if (n->tag[aa.node] == APP) {
        Port h = WIRE(n, ((Port){aa.node, 0}));
        if (h.node >= 0 && h.node < n->nn && !n->dead[h.node] && n->tag[h.node] == LAM)
          if (gpu_foldable_head(n, h.node)) return 0;
      }
    }
    return 1;                                                 /* beta */
  }
  /* DUP x DUP: the kernel only annihilates.  With EQUAL gauges that is exactly
     what the base engine does; with differing gauges the base engine *commutes*
     the two fans (Lafont's delta-delta rule), which the kernel does not
     implement, so those redexes must be left to the base engine. */
  if (t1 == DUP && t2 == DUP)
    return scope_eq(n, n->scope[p1.node], n->scope[p2.node]);
  return 0;                                              /* commute / erase */
}

/* The pair a redex names, as the core orders it (the lower tag first), and its rule: 0 beta, 1 annihilation,
   -1 not one the device reduces now (a node gone, the principals no longer facing, a commutation). */
static int r_rule(const Net *n, Port *p1, Port *p2) {
  if (p1->node <= 0 || p2->node <= 0 || p1->node >= n->nn || p2->node >= n->nn || p1->node == p2->node) return -1;
  if (n->dead[p1->node] || n->dead[p2->node] || p1->port || p2->port) return -1;
  if (WIRE(n, *p1).node != p2->node || WIRE(n, *p1).port != 0 || WIRE(n, *p2).node != p1->node || WIRE(n, *p2).port != 0) return -1;
  if (n->tag[p1->node] > n->tag[p2->node]) { Port t = *p1; *p1 = *p2; *p2 = t; }
  int t1 = n->tag[p1->node], t2 = n->tag[p2->node];
  if (t1 == LAM && t2 == APP) return 0;
  if (t1 == DUP && t2 == DUP && scope_eq(n, n->scope[p1->node], n->scope[p2->node])) return 1;
  return -1;
}

/* per-node marks for this wave: a node in a sent pair (r_pair), or next to one (r_near) */
static unsigned *r_pair, *r_near, r_wave; static int r_cap;
static Port *r_sent; static int r_sentcap;

static int gpu_reduce(Net *n, Port *redexes, int nred, int64_t limit, int *changed) {
  if (!gpu_ready || !pipe_ready || nred <= 0 || n->steps >= limit) return 0;
  if (r_cap < n->nn) {
    int c = n->nn * 2;
    unsigned *a = realloc(r_pair, sizeof *a * (size_t)c), *b = realloc(r_near, sizeof *b * (size_t)c);
    if (!a || !b) { r_pair = a; r_near = b; r_cap = 0; return 0; }
    r_pair = a; r_near = b;
    memset(r_pair + r_cap, 0, sizeof *a * (size_t)(c - r_cap)); memset(r_near + r_cap, 0, sizeof *b * (size_t)(c - r_cap));
    r_cap = c;
  }
  if (++r_wave == 0) { memset(r_pair, 0, sizeof *r_pair * (size_t)r_cap); memset(r_near, 0, sizeof *r_near * (size_t)r_cap); r_wave = 1; }
  if (!buf_need(&r_in, (VkDeviceSize)nred * 4) || !buf_need(&r_out, (VkDeviceSize)nred * 24)) return 0;
  if (r_sentcap < nred * 2) { Port *t = realloc(r_sent, sizeof *t * (size_t)nred * 2); if (!t) return 0; r_sent = t; r_sentcap = nred * 2; }
  uint32_t *in = r_in.map; uint32_t ng = 0;
  Port *fb = NULL; int nfb = 0;
  for (int i = 0; i < nred; i++) {
    Port p1 = redexes[i*2], p2 = redexes[i*2+1];
    int rule = r_rule(n, &p1, &p2), a = p1.node, b = p2.node, ok = rule >= 0;
    if (ok && (r_pair[a] == r_wave || r_pair[b] == r_wave || r_near[a] == r_wave || r_near[b] == r_wave)) ok = 0;
    uint32_t w = (uint32_t)(rule > 0) << (6 * 3);   /* (the bit after the six ports' fields) */
    for (int j = 0; ok && j < 6; j++) {
      Port e = n->wire[(j < 3 ? a : b) * 3 + j % 3];
      uint32_t t = e.node < 0 ? 7u : e.node == a ? (uint32_t)e.port : e.node == b ? 3u + (uint32_t)e.port : 6u;
      if (t == 6u && r_pair[e.node] == r_wave) ok = 0;      /* wired to a pair this wave sends */
      w |= t << (3 * j);
    }
    if (!ok) {   /* the base engine's, after the wave (it reads the net as the wave leaves it) */
      if (!fb) fb = malloc(sizeof *fb * (size_t)nred * 2);
      if (fb) { fb[nfb++] = redexes[i*2]; fb[nfb++] = redexes[i*2+1]; }
      continue;
    }
    r_pair[a] = r_pair[b] = r_wave;
    for (int j = 0; j < 6; j++) { Port e = n->wire[(j < 3 ? a : b) * 3 + j % 3]; if (e.node >= 0 && e.node != a && e.node != b) r_near[e.node] = r_wave; }
    r_sent[ng * 2] = p1; r_sent[ng * 2 + 1] = p2; in[ng++] = w;
  }
  if (ng && !r_dispatch(ng)) {          /* the device failed this wave: the host computes the same ops */
    if (k_dbg()) fprintf(stderr, "[gpu] dispatch failed: %u redexes on the host\n", ng);
    for (uint32_t r = 0; r < ng; r++) r_ops(in[r], (uint32_t *)r_out.map + r * 6);
  }
  const uint32_t *out = r_out.map;
  int self = getenv("LIN_GPU_SELFTEST") != NULL; long bad = 0;
  for (uint32_t r = 0; r < ng; r++) {
    const uint32_t *op = out + r * 6; uint32_t want[6];
    if (self) { r_ops(in[r], want); if (memcmp(want, op, sizeof want)) { bad++; op = want; } }
    int a = r_sent[r * 2].node, b = r_sent[r * 2 + 1].node;
    for (int k = 0; k < 6 && op[k]; k++) {
      int j = (op[k] >> 4) & 15, jj = op[k] & 15;
      Port e0 = n->wire[(j < 3 ? a : b) * 3 + j % 3];
      if ((op[k] >> 8) == R_SEVER) net_sever(n, e0);
      else net_link(n, e0, n->wire[(jj < 3 ? a : b) * 3 + jj % 3], 1);
    }
    net_retire_pair(n, a, b);
    n->steps++; (*changed)++;
  }
  if (self && ng) fprintf(stderr, "[GPU selftest] %s (%u redexes, %ld differed from the host)\n", bad ? "MISMATCH" : "OK", ng, bad);
  if (k_dbg() && ng) fprintf(stderr, "[gpu] %u redexes on the device, %d on the host\n", ng, nfb / 2);
  for (int i = 0; i + 1 < nfb; i += 2) {
    Port p1 = fb[i], p2 = fb[i+1];
    if (n->steps >= limit) { lin_enqueue(n, p1, p2); continue; }    /* (still the core's to reduce) */
    if (p1.node > 0 && p2.node > 0 && p1.node < n->nn && p2.node < n->nn && !n->dead[p1.node] && !n->dead[p2.node]
        && WIRE(n, p1).node == p2.node && WIRE(n, p1).port == p2.port && net_interact(n, p1, p2)) { (*changed)++; n->steps++; }
  }
  free(fb);
  return nred;
}


LinDriver lin_gpu_driver = {
  .magic = LIN_DRIVER_MAGIC, .abi = LIN_DRIVER_ABI, .net_size = (uint32_t)sizeof(Net),
  .size = (uint32_t)sizeof(LinDriver),   /* the ABI contract in BOTH directions: the core reads only these, and a plugin that does not reach `slot` is REFUSED (a missing `.size` read every hook as absent and made this driver inert while it reported itself the active strategy) */
  .name = "gpu", .description = "Vulkan compute: fixed-rule interaction reduction",
  .caps = LIN_CAP_FIXED, .priority = 20,
  .claim = gpu_claim, .reduce = gpu_reduce,
};
