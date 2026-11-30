// Resolution, and the entry points that cannot be generated: they are called before an instance
// exists, so there is no handle to resolve them through.
//
// SPDX-License-Identifier: MIT
//
// Modified 2026-11 (fix/vulkan-instance-lifecycle) for the PS4 port. Copy of orbis-porting-kit
// 213b0c38ff25ea7ca402c8844a6494086d0f1cae, vkloader/vkloader.c; ps4-port/CMakeLists.txt builds this file instead
// of the kit's. Upstream kept the first VkInstance for the whole process, also after it was destroyed, so a name
// first called under a later instance was looked up through a freed handle (vkCreateQueryPool came back NULL).
// The live instances are tracked here. Host test: ps4-port/tests/vkloader_test.c.

#include "vkloader.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__PS4__) || defined(__ORBIS__)
#include <orbis/libkernel.h>
#endif

// The instances created through vkCreateInstance and not yet destroyed, oldest first. A non-global name is resolved
// through one of these and never through anything else. One driver: the pointers it returns are its own functions and
// dispatching trampolines, not tied to the instance they were asked through, so the per-thunk cache in vkthunks.c
// stays valid after that instance is gone. RPCS3 holds one instance at a time; the table only bounds the unexpected.
#define VKL_MAX_INSTANCES 16

// Guards the three variables below. Held across every lookup through a live instance, so that vkDestroyInstance
// cannot hand a handle to the driver while another thread is still looking through it. Nothing is logged under it.
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static VkInstance      g_live[VKL_MAX_INSTANCES];
static unsigned        g_live_count;
static unsigned        g_created; // successful, tracked creations of this process

/* ⚠ A FILE TOO, BECAUSE klog IS NOT WHERE THIS PROJECT READS. vkl_missing aborts, and until now it said so only
 * through sceKernelDebugOutText - so a run that died on a missing entry point looked, in every log this project
 * actually collects, exactly like a run that died anywhere else. That cost a round of suspicion aimed at Mesa's
 * WSI while the loader was never ruled out.
 *
 * Its own file, truncated by the first line of each process: the driver and the title own their own files. */
static FILE          *g_file;
static pthread_once_t g_file_once = PTHREAD_ONCE_INIT;

static void
vkl_open_file(void)
{
  g_file = fopen("/data/tempest-vkloader.log", "w");
}

static FILE *
vkl_file(void)
{
  pthread_once(&g_file_once, vkl_open_file);
  return g_file;
}

static void
vkl_log(const char *fmt, const char *a)
{
  char line[256];
  snprintf(line, sizeof(line), fmt, a);
  FILE *const lf = vkl_file();
  if(lf != NULL) {
    fprintf(lf, "%s\n", line);
    fflush(lf);
    }
#if defined(__PS4__) || defined(__ORBIS__)
  // ⚠ THE DEBUG LOG, NOT stdout. A statically linked eboot's stdout goes nowhere unless the title redirected
  // it, and a loader runs before a title has decided anything. sceKernelDebugOutText is the one channel that
  // works from the first instruction.
  sceKernelDebugOutText(0, line);
  sceKernelDebugOutText(0, "\n");
#else
  fputs(line, stderr);
  fputc('\n', stderr);
#endif
}

static void
vkl_counts(unsigned *live, unsigned *created)
{
  pthread_mutex_lock(&g_lock);
  *live    = g_live_count;
  *created = g_created;
  pthread_mutex_unlock(&g_lock);
}

void
vkl_missing(const char *name)
{
  unsigned live, created;
  vkl_counts(&live, &created);

  char what[192];
  snprintf(what, sizeof(what), "%s could not be resolved (instances: %u live, %u created)", name, live, created);
  vkl_log("vkloader: FATAL - %s", what);
  // ⚠ TRAP RATHER THAN RETURN. Returning would let the caller read an uninitialised out-parameter and blame
  // the next thing to touch it; abort() names this file in the backtrace. Nothing about the run is salvageable
  // once the engine calls an entry point the driver does not have.
  abort();
}

PFN_vkVoidFunction
vkl_resolve(const char *name)
{
  PFN_vkVoidFunction p = NULL;

  pthread_mutex_lock(&g_lock);
  const unsigned live = g_live_count;
  // Newest first. An older live instance is asked only when the newer ones do not offer the name (an extension
  // that only that one enabled).
  for(unsigned i = live; i > 0 && p == NULL; --i)
    p = vk_icdGetInstanceProcAddr(g_live[i - 1], name);
  if(live == 0)
    // No instance: the driver answers the global entry points only, anything else stays NULL.
    p = vk_icdGetInstanceProcAddr(VK_NULL_HANDLE, name);
  pthread_mutex_unlock(&g_lock);

  if(p == NULL)
    vkl_log("vkloader: %s unresolved", name);
  return p;
}

// ---------------------------------------------------------------- the hand-written entry points
//
// These are hand-written because the generated thunks cannot do their job: the global ones are answered with a NULL
// instance and are called BEFORE any instance exists, and vkCreateInstance / vkDestroyInstance maintain the table
// every later resolve depends on. Everything else is in vkthunks.c and is generated; its weak vkDestroyInstance
// loses to the definition below.

VKAPI_ATTR VkResult VKAPI_CALL
vkCreateInstance(const VkInstanceCreateInfo *pCreateInfo, const VkAllocationCallbacks *pAllocator,
                 VkInstance *pInstance)
{
  PFN_vkCreateInstance pfn = (PFN_vkCreateInstance)vk_icdGetInstanceProcAddr(NULL, "vkCreateInstance");
  if(pfn == NULL) {
    vkl_log("vkloader: FATAL - the ICD does not answer %s with a NULL instance", "vkCreateInstance");
    abort();
    }

  const VkResult r = pfn(pCreateInfo, pAllocator, pInstance);
  if(r != VK_SUCCESS)
    return r;

  pthread_mutex_lock(&g_lock);
  const bool tracked = g_live_count < VKL_MAX_INSTANCES;
  if(tracked) {
    g_live[g_live_count++] = *pInstance;
    ++g_created;
    }
  const unsigned live = g_live_count, created = g_created;
  pthread_mutex_unlock(&g_lock);

  if(!tracked) {
    // An instance that cannot be tracked could not be destroyed through this file either: give it back now.
    PFN_vkDestroyInstance destroy =
      (PFN_vkDestroyInstance)vk_icdGetInstanceProcAddr(*pInstance, "vkDestroyInstance");
    if(destroy == NULL)
      vkl_missing("vkDestroyInstance");
    destroy(*pInstance, pAllocator);
    *pInstance = VK_NULL_HANDLE;
    vkl_log("vkloader: %s refused - too many live instances", "vkCreateInstance");
    return VK_ERROR_INITIALIZATION_FAILED;
    }

  // Silent for the first instance, as before: the log file is only created when there is something to say.
  if(created > 1) {
    char what[96];
    snprintf(what, sizeof(what), "#%u created, %u live", created, live);
    vkl_log("vkloader: instance %s", what);
    }
  return r;
}

VKAPI_ATTR void VKAPI_CALL
vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks *pAllocator)
{
  if(instance == VK_NULL_HANDLE)
    return;

  // Out of the table BEFORE the driver frees it: from here on no resolve can reach the handle.
  bool tracked = false;
  pthread_mutex_lock(&g_lock);
  for(unsigned i = 0; i < g_live_count; ++i) {
    if(g_live[i] != instance)
      continue;
    for(unsigned j = i + 1; j < g_live_count; ++j)
      g_live[j - 1] = g_live[j];
    g_live[--g_live_count] = VK_NULL_HANDLE;
    tracked = true;
    break;
    }
  pthread_mutex_unlock(&g_lock);

  if(!tracked) {
    // Destroyed before, or never created here: handing it to the driver could touch freed memory.
    vkl_log("vkloader: %s ignored - not a live instance", "vkDestroyInstance");
    return;
    }

  // Looked up through the instance being destroyed, which is still valid and now private to this call.
  PFN_vkDestroyInstance pfn = (PFN_vkDestroyInstance)vk_icdGetInstanceProcAddr(instance, "vkDestroyInstance");
  if(pfn == NULL)
    vkl_missing("vkDestroyInstance");
  pfn(instance, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL
vkEnumerateInstanceExtensionProperties(const char *pLayerName, uint32_t *pPropertyCount,
                                       VkExtensionProperties *pProperties)
{
  PFN_vkEnumerateInstanceExtensionProperties pfn =
    (PFN_vkEnumerateInstanceExtensionProperties)vk_icdGetInstanceProcAddr(
      NULL, "vkEnumerateInstanceExtensionProperties");
  if(pfn == NULL)
    vkl_missing("vkEnumerateInstanceExtensionProperties");
  return pfn(pLayerName, pPropertyCount, pProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL
vkEnumerateInstanceLayerProperties(uint32_t *pPropertyCount, VkLayerProperties *pProperties)
{
  // ⚠ ANSWERED HERE, NOT FORWARDED. Layers are the loader's mechanism and there is no loader, so the honest
  // answer is "none" - which is also what the engine wants to hear: vulkanapi.cpp only asks in order to decide
  // whether validation is available. An ICD is not required to implement this at all.
  (void)pProperties;
  if(pPropertyCount != NULL)
    *pPropertyCount = 0;
  return VK_SUCCESS;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetInstanceProcAddr(VkInstance instance, const char *pName)
{
  // Straight through: this IS the ICD's own entry point, and the engine calls it directly for extension
  // functions (vdevice.cpp:285,538-539, vpoolcache.cpp:28). Answering from our own table instead would add a
  // second source of truth for no gain.
  return vk_icdGetInstanceProcAddr(instance, pName);
}
