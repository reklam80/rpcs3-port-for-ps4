// Host test of the PS4 Vulkan loader's instance lifecycle (ps4-port/vkloader/vkloader.c) against a fake ICD, linked
// with the porting kit's generated thunks so that the calls take the console's path (vkCreateQueryPool thunk ->
// vkl_resolve -> vk_icdGetInstanceProcAddr). Each scenario runs in a child process of its own: the thunks cache their
// pointers for the life of a process.
//
// The fake ICD ends the child with exit code 99 when a name is looked up through, or a destroy is made of, an
// instance that is not alive. 'stress' runs threads instead and relies on AddressSanitizer / ThreadSanitizer: the
// fake reads the instance's memory on every lookup and frees it on destroy.
//
// Build (from the repo root; KIT = orbis-porting-kit, VK = the Mesa bundle's include directory):
//   gcc -std=c11 -O1 -g -Wall -Wextra -pthread -D_GNU_SOURCE -I $VK -I $KIT/vkloader
//       ps4-port/tests/vkloader_test.c ps4-port/vkloader/vkloader.c $KIT/vkloader/vkthunks.c -o vkloader_test
//   ./vkloader_test            all scenarios
//   ./vkloader_test stress     concurrency (add -fsanitize=address or -fsanitize=thread to the build)
#include "vkloader.h"

#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if(!(x)) { fprintf(stderr, "check failed: %s (line %d)\n", #x, __LINE__); _exit(1); } } while(0)
#define STALE_EXIT 99
#define CAPACITY 16 // VKL_MAX_INSTANCES

// ---------------------------------------------------------------- the fake ICD

typedef struct { unsigned magic; bool has_extension; } fake_instance;
#define MAGIC 0x1c0ffeeu

static bool s_stress;                 // no registry (its lock would hide races of the loader)
static fake_instance *s_alive[64];    // deterministic mode
static fake_instance *s_last_lookup;  // deterministic mode: instance of the last non-NULL lookup
static atomic_uint s_creates, s_destroys, s_pool_calls, s_pool_lookups;
static VkResult s_create_result = VK_SUCCESS, s_pool_result = VK_SUCCESS;
static bool s_lack_query_pool;
static const VkAllocationCallbacks *s_destroy_allocator;

static int alive_slot(const fake_instance *i)
{
  for(int n = 0; n < 64; ++n)
    if(s_alive[n] == i)
      return n;
  return -1;
}

static VKAPI_ATTR VkResult VKAPI_CALL
fake_CreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *a, VkInstance *out)
{
  (void)a;
  if(s_create_result != VK_SUCCESS)
    return s_create_result;
  fake_instance *const i = calloc(1, sizeof(*i));
  CHECK(i != NULL);
  i->magic = MAGIC;
  i->has_extension = info != NULL && info->enabledExtensionCount != 0;
  if(!s_stress) {
    const int slot = alive_slot(NULL);
    CHECK(slot >= 0);
    s_alive[slot] = i;
    }
  atomic_fetch_add(&s_creates, 1);
  *out = (VkInstance)i;
  return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL
fake_DestroyInstance(VkInstance handle, const VkAllocationCallbacks *a)
{
  fake_instance *const i = (fake_instance *)handle;
  if(!s_stress) {
    const int slot = alive_slot(i);
    if(slot < 0)
      _exit(STALE_EXIT);
    s_alive[slot] = NULL;
    s_destroy_allocator = a;
    }
  atomic_fetch_add(&s_destroys, 1);
  i->magic = 0;
  free(i);
}

static VKAPI_ATTR VkResult VKAPI_CALL
fake_CreateQueryPool(VkDevice d, const VkQueryPoolCreateInfo *info, const VkAllocationCallbacks *a, VkQueryPool *out)
{
  (void)d; (void)info; (void)a;
  atomic_fetch_add(&s_pool_calls, 1);
  if(s_pool_result == VK_SUCCESS)
    *out = (VkQueryPool)(uintptr_t)0x51;
  return s_pool_result;
}

static VKAPI_ATTR VkResult VKAPI_CALL
fake_EnumerateInstanceVersion(uint32_t *v) { *v = VK_API_VERSION_1_3; return VK_SUCCESS; }

static VKAPI_ATTR void VKAPI_CALL fake_ExtensionOnly(void) {}

PFN_vkVoidFunction
vk_icdGetInstanceProcAddr(VkInstance handle, const char *name)
{
  fake_instance *const i = (fake_instance *)handle;
  if(i != NULL) {
    if(!s_stress) {
      if(alive_slot(i) < 0)
        _exit(STALE_EXIT);
      s_last_lookup = i;
      }
    CHECK(i->magic == MAGIC); // a freed instance is an AddressSanitizer report here
    if(s_stress) {
      sched_yield();          // widen the window a missing lock would need
      CHECK(i->magic == MAGIC);
      }
    }
  if(strcmp(name, "vkCreateInstance") == 0)
    return (PFN_vkVoidFunction)fake_CreateInstance;
  if(strcmp(name, "vkEnumerateInstanceVersion") == 0)
    return (PFN_vkVoidFunction)fake_EnumerateInstanceVersion;
  if(i == NULL)
    return NULL;
  if(strcmp(name, "vkDestroyInstance") == 0)
    return (PFN_vkVoidFunction)fake_DestroyInstance;
  if(strcmp(name, "vkCreateQueryPool") == 0) {
    atomic_fetch_add(&s_pool_lookups, 1);
    return s_lack_query_pool ? NULL : (PFN_vkVoidFunction)fake_CreateQueryPool;
    }
  if(strcmp(name, "vkCreateHeadlessSurfaceEXT") == 0)
    return i->has_extension ? fake_ExtensionOnly : NULL;
  return NULL;
}

// ---------------------------------------------------------------- helpers

static VkInstance create(bool with_extension)
{
  static const char *const names[] = {"VK_EXT_headless_surface"};
  VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  if(with_extension) {
    info.enabledExtensionCount = 1;
    info.ppEnabledExtensionNames = names;
    }
  VkInstance out = VK_NULL_HANDLE;
  CHECK(vkCreateInstance(&info, NULL, &out) == VK_SUCCESS);
  CHECK(out != VK_NULL_HANDLE);
  return out;
}

static VkResult query_pool(VkQueryPool *out)
{
  const VkQueryPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                      .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 8};
  return vkCreateQueryPool((VkDevice)(uintptr_t)0x10, &info, NULL, out);
}

static void resolves_through(VkInstance expected)
{
  s_last_lookup = NULL;
  CHECK(vkl_resolve("vkCreateQueryPool") != NULL);
  CHECK(s_last_lookup == (fake_instance *)expected);
}

// ---------------------------------------------------------------- scenarios

// The console failure: the first instance never used a query pool and is gone; the second one asks for it.
static void first_use_under_a_later_instance(void)
{
  const VkInstance a = create(false);
  vkDestroyInstance(a, NULL);
  const VkInstance b = create(false);
  VkQueryPool pool = VK_NULL_HANDLE;
  CHECK(query_pool(&pool) == VK_SUCCESS);
  CHECK(pool != VK_NULL_HANDLE && s_pool_calls == 1);
  CHECK(s_last_lookup == (fake_instance *)b);
}

static void cached_pointer_survives_recreation(void)
{
  VkQueryPool pool;
  const VkInstance a = create(false);
  CHECK(query_pool(&pool) == VK_SUCCESS);
  vkDestroyInstance(a, NULL);
  create(false);
  CHECK(query_pool(&pool) == VK_SUCCESS);
  CHECK(s_pool_calls == 2 && s_pool_lookups == 1);
}

static void many_create_destroy_cycles(void)
{
  for(int n = 0; n < 1000; ++n) {
    const VkInstance i = create(false);
    resolves_through(i);
    vkDestroyInstance(i, NULL);
    }
  CHECK(s_creates == 1000 && s_destroys == 1000);
}

static void two_live_destroy_newest_first(void)
{
  const VkInstance a = create(false), b = create(false);
  resolves_through(b);
  vkDestroyInstance(b, NULL);
  resolves_through(a);
}

static void two_live_destroy_oldest_first(void)
{
  const VkInstance a = create(false), b = create(false), c = create(false);
  vkDestroyInstance(b, NULL); // the middle one: the table closes the gap
  resolves_through(c);
  vkDestroyInstance(a, NULL);
  resolves_through(c);
  vkDestroyInstance(c, NULL);
  CHECK(vkl_resolve("vkCreateQueryPool") == NULL);
}

static void older_instance_offers_an_extension(void)
{
  create(true);
  create(false);
  CHECK(vkl_resolve("vkCreateHeadlessSurfaceEXT") != NULL);
}

static void no_live_instance(void)
{
  const VkInstance a = create(false);
  vkDestroyInstance(a, NULL);
  CHECK(vkl_resolve("vkCreateQueryPool") == NULL);
  uint32_t version = 0;
  CHECK(vkEnumerateInstanceVersion(&version) == VK_SUCCESS && version != 0);
}

static void thunk_without_instance_aborts(void) // expects SIGABRT
{
  const VkInstance a = create(false);
  vkDestroyInstance(a, NULL);
  VkQueryPool pool;
  query_pool(&pool);
}

static void missing_function_aborts(void) // expects SIGABRT: no stand-in, no success
{
  s_lack_query_pool = true;
  create(false);
  VkQueryPool pool;
  query_pool(&pool);
}

static void driver_error_is_passed_through(void)
{
  s_pool_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
  create(false);
  VkQueryPool pool = VK_NULL_HANDLE;
  CHECK(query_pool(&pool) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
  CHECK(pool == VK_NULL_HANDLE && s_pool_calls == 1);
}

static void destroy_null_is_a_no_op(void)
{
  vkDestroyInstance(VK_NULL_HANDLE, NULL);
  const VkInstance a = create(false);
  vkDestroyInstance(VK_NULL_HANDLE, NULL);
  resolves_through(a);
  CHECK(s_destroys == 0);
}

static void second_destroy_is_ignored(void)
{
  const VkInstance a = create(false), b = create(false);
  vkDestroyInstance(a, NULL);
  vkDestroyInstance(a, NULL);
  CHECK(s_destroys == 1);
  resolves_through(b);
}

static void failed_creation_is_not_tracked(void)
{
  const VkInstance a = create(false);
  s_create_result = VK_ERROR_OUT_OF_HOST_MEMORY;
  VkInstance out = VK_NULL_HANDLE;
  const VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  CHECK(vkCreateInstance(&info, NULL, &out) == VK_ERROR_OUT_OF_HOST_MEMORY);
  resolves_through(a);
  vkDestroyInstance(a, NULL);
  CHECK(vkl_resolve("vkCreateQueryPool") == NULL);
}

static void table_full(void)
{
  VkInstance all[CAPACITY];
  for(int n = 0; n < CAPACITY; ++n)
    all[n] = create(false);
  VkInstance extra = (VkInstance)(uintptr_t)1;
  const VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  CHECK(vkCreateInstance(&info, NULL, &extra) == VK_ERROR_INITIALIZATION_FAILED);
  CHECK(extra == VK_NULL_HANDLE && s_destroys == 1);
  resolves_through(all[CAPACITY - 1]);
  vkDestroyInstance(all[0], NULL);
  resolves_through(create(false));
}

static void allocator_is_forwarded(void)
{
  static VkAllocationCallbacks callbacks;
  vkDestroyInstance(create(false), &callbacks);
  CHECK(s_destroy_allocator == &callbacks);
}

// ---------------------------------------------------------------- concurrency

static atomic_bool s_stop;

static void *churn(void *arg)
{
  (void)arg;
  for(int n = 0; n < 3000; ++n)
    vkDestroyInstance(create(false), NULL);
  return NULL;
}

static void *resolver(void *arg)
{
  (void)arg;
  while(!atomic_load(&s_stop)) {
    // An unknown name walks every live instance and then logs; a known one stops at the newest.
    (void)vkl_resolve("vkCreateQueryPool");
    sched_yield();
    }
  return NULL;
}

static int stress(void)
{
  s_stress = true;
  // The resolvers log a line whenever no instance is live: keep the report readable.
  CHECK(freopen("/dev/null", "w", stdout) != NULL);
  pthread_t c[4], r[4];
  for(int n = 0; n < 4; ++n)
    CHECK(pthread_create(&r[n], NULL, resolver, NULL) == 0);
  for(int n = 0; n < 4; ++n)
    CHECK(pthread_create(&c[n], NULL, churn, NULL) == 0);
  for(int n = 0; n < 4; ++n)
    pthread_join(c[n], NULL);
  atomic_store(&s_stop, true);
  for(int n = 0; n < 4; ++n)
    pthread_join(r[n], NULL);
  CHECK(s_creates == 12000 && s_destroys == 12000);
  fprintf(stderr, "vkloader_test: stress OK (%u created, %u destroyed)\n", (unsigned)s_creates, (unsigned)s_destroys);
  return 0;
}

// ---------------------------------------------------------------- runner

int main(int argc, char **argv)
{
  if(argc > 1 && strcmp(argv[1], "stress") == 0)
    return stress();

  static const struct { const char *name; void (*run)(void); bool aborts; } scenarios[] = {
    {"first_use_under_a_later_instance", first_use_under_a_later_instance, false},
    {"cached_pointer_survives_recreation", cached_pointer_survives_recreation, false},
    {"many_create_destroy_cycles", many_create_destroy_cycles, false},
    {"two_live_destroy_newest_first", two_live_destroy_newest_first, false},
    {"two_live_destroy_oldest_first", two_live_destroy_oldest_first, false},
    {"older_instance_offers_an_extension", older_instance_offers_an_extension, false},
    {"no_live_instance", no_live_instance, false},
    {"thunk_without_instance_aborts", thunk_without_instance_aborts, true},
    {"missing_function_aborts", missing_function_aborts, true},
    {"driver_error_is_passed_through", driver_error_is_passed_through, false},
    {"destroy_null_is_a_no_op", destroy_null_is_a_no_op, false},
    {"second_destroy_is_ignored", second_destroy_is_ignored, false},
    {"failed_creation_is_not_tracked", failed_creation_is_not_tracked, false},
    {"table_full", table_full, false},
    {"allocator_is_forwarded", allocator_is_forwarded, false},
  };

  int failed = 0;
  const int count = (int)(sizeof(scenarios) / sizeof(scenarios[0]));
  for(int n = 0; n < count; ++n) {
    fflush(NULL);
    const pid_t pid = fork();
    CHECK(pid >= 0);
    if(pid == 0) {
      // The loader's own lines would drown the results.
      CHECK(freopen("/dev/null", "w", stderr) != NULL || scenarios[n].aborts);
      scenarios[n].run();
      _exit(0);
      }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    const bool ok = scenarios[n].aborts ? WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT
                                        : WIFEXITED(status) && WEXITSTATUS(status) == 0;
    const char *why = "";
    if(!ok && WIFEXITED(status) && WEXITSTATUS(status) == STALE_EXIT)
      why = " (a dead instance reached the driver)";
    printf("%s %s%s\n", ok ? "PASS" : "FAIL", scenarios[n].name, why);
    failed += !ok;
    }
  printf("vkloader_test: %d of %d scenarios passed\n", count - failed, count);
  return failed != 0;
}
