//
// Copyright (c) 2019-2026 IOTech
//
// SPDX-License-Identifier: Apache-2.0
//
#include "iot/data.h"
#include "data-impl.h"
#include "iot/base64.h"
#include "iot/hash.h"
#include "iot/uuid.h"
#include <stdarg.h>
#include <float.h>
#include <math.h>

#if defined(__x86_64__) || defined(__i386__)
  #include <immintrin.h>
  #define cpu_relax() _mm_pause()
#elif defined(__aarch64__) || defined(__arm__)
  #define cpu_relax() __asm__ __volatile__("yield" ::: "memory")
#elif defined(__riscv)
  // Encoding of the pause instruction, a no-op on processors without the Zihintpause extension
  #define cpu_relax() __asm__ __volatile__(".insn i 0x0F, 0, x0, x0, 0x010" ::: "memory")
#endif

#ifdef NDEBUG
#define IOT_DATA_CACHE
#ifndef __ZEPHYR__
#define IOT_DATA_CACHE_KEY // Return thread local cache to shared cache on (pthread) thread exit
#endif
#define IOT_LOCAL_CACHE_LIMIT 2048u
#define IOT_BATCH_SIZE 64u
#endif

#define IOT_DATA_IS_COMPOSED_TYPE(t) ((t) >= IOT_DATA_VECTOR && (t) <= IOT_DATA_MAP)
#define IOT_DATA_IS_FLOAT_TYPE(t) ((t) == IOT_DATA_FLOAT32 || (t) == IOT_DATA_FLOAT64)
#define IOT_DATA_IS_INT_TYPE(t) ((t) >= IOT_DATA_INT8 && (t) <= IOT_DATA_UINT64)
#define IOT_DATA_IS_SIGNED_TYPE(t) ((t) == IOT_DATA_INT8 || (t) == IOT_DATA_INT16 || (t) == IOT_DATA_INT32 || (t) == IOT_DATA_INT64)

#define IOT_DATA_TYPES (IOT_DATA_INVALID + 1)
#define IOT_MEMORY_BLOCK_SIZE 4096u
#define IOT_VAL_BUFF_SIZE 31u

static const char * iot_data_type_names [IOT_DATA_TYPES] = {"Int8","UInt8","Int16","UInt16","Int32","UInt32","Int64","UInt64","Float32","Float64","Bool","Pointer","String","Null","Binary","Array","Vector","List","Map","Multi", "Invalid"};
static const uint8_t iot_data_type_sizes [IOT_DATA_BINARY + 1] = {1u, 1u, 2u, 2u, 4u, 4u, 8u, 8u, 4u, 8u, sizeof (bool), sizeof (void*), sizeof (char*), 0u, 1u };
iot_data_static_t iot_data_order = { 0 };
static const char * iot_data_const_strings [] = { "category","config","name","meta","state","stats","type",NULL };
static _Thread_local bool iot_data_alloc_from_heap = false; /* Thread specific memory allocation policy */
#ifdef IOT_DATA_CACHE
static _Atomic iot_cache_head_t iot_data_cache_head; // Zero initialised
static _Thread_local iot_block_t * iot_local_cache_head = NULL;
static _Thread_local uint32_t iot_local_cache_count = 0;
#endif

iot_data_consts_t iot_data_consts = { 0 };

typedef enum iot_node_colour_t
{
  IOT_NODE_BLACK = 0,
  IOT_NODE_RED = 1
} __attribute__ ((__packed__)) iot_node_colour_t;

typedef union iot_data_union_t
{
  int8_t i8;
  uint8_t ui8;
  int16_t i16;
  uint16_t ui16;
  int32_t i32;
  uint32_t ui32;
  int64_t i64;
  uint64_t ui64;
  float f32;
  double f64;
  bool bl;
  char * str;
} iot_data_union_t;

typedef struct iot_data_value_base_t
{
  iot_data_t base;
  iot_data_union_t value;
} iot_data_value_base_t;

typedef struct iot_data_array_t
{
  iot_data_t base;
  uint32_t length;
  void * data;
} iot_data_array_t;

typedef struct iot_data_vector_t
{
  iot_data_t base;
  uint32_t size;
  iot_data_t ** values;
} iot_data_vector_t;

typedef struct iot_node_t
{
  struct iot_node_t * parent;
  struct iot_node_t * left;
  struct iot_node_t * right;
  iot_data_t * key;
  iot_data_t * value;
  iot_node_colour_t colour;
  bool heap : 1;
} iot_node_t;

typedef struct iot_data_map_t
{
  iot_data_t base;
  uint32_t size;
  iot_node_t * tree;
} iot_data_map_t;

typedef struct iot_element_t
{
  struct iot_element_t * next;
  struct iot_element_t * prev;
  iot_data_t * value;
  uint32_t priority;
  uint32_t length;
  bool heap : 1;
} iot_element_t;

/* Note: Due to size constraints, list length is carried by head element */

typedef struct iot_data_list_t
{
  iot_data_t base;
  iot_element_t * head;
  iot_element_t * tail;
} iot_data_list_t;

typedef struct iot_data_pointer_t
{
  iot_data_t base;
  void * value;
  void (*free_fn) (void*);
} iot_data_pointer_t;

// Determine minimum block size that can hold all iot_data types, maximum size of
// value string cache buffer and number of blocks per allocated memory chunk.

#define IOT_DATA_MAX (sizeof (iot_node_t))
#define IOT_DATA_BLOCK_SIZE (((IOT_DATA_MAX + 7) / 8) * 8)
#define IOT_DATA_BLOCKS ((IOT_MEMORY_BLOCK_SIZE / IOT_DATA_BLOCK_SIZE) - 1)
#define IOT_DATA_VALUE_BUFF_SIZE (IOT_DATA_BLOCK_SIZE - sizeof (iot_data_value_base_t))

typedef struct iot_data_value_t
{
  iot_data_t base;
  iot_data_union_t value;
  char buff [IOT_DATA_VALUE_BUFF_SIZE];
} iot_data_value_t;

// Total size of this struct should be <= IOT_MEMORY_BLOCK_SIZE, chunks must be 8 byte aligned.
typedef struct iot_memory_block_t
{
  uint64_t chunks [(IOT_DATA_BLOCKS * IOT_DATA_BLOCK_SIZE) / (sizeof (uint64_t))];
  struct iot_memory_block_t * next;
} iot_memory_block_t;

typedef struct iot_data_struct_dummy_t
{
  iot_data_static_t s1;
  iot_data_static_t s2;
} iot_data_struct_dummy_t;

// Data size and alignment sanity checks

_Static_assert ((IOT_DATA_BLOCK_SIZE % 8) == 0, "IOT_DATA_BLOCK_SIZE not 8 byte multiple");
_Static_assert (sizeof (iot_data_value_t) == IOT_DATA_BLOCK_SIZE, "size of iot_data_value not equal to IOT_DATA_BLOCK_SIZE");
_Static_assert (sizeof (iot_data_map_t) <= IOT_DATA_BLOCK_SIZE, "iot_data_map bigger than IOT_DATA_BLOCK_SIZE");
_Static_assert (sizeof (iot_data_pointer_t) <= IOT_DATA_BLOCK_SIZE, "iot_data_pointer bigger than IOT_DATA_BLOCK_SIZE");
_Static_assert (sizeof (iot_data_vector_t) <= IOT_DATA_BLOCK_SIZE, "iot_data_vector bigger than IOT_DATA_BLOCK_SIZE");
#ifdef IOT_DATA_CACHE
_Static_assert (sizeof (iot_block_batch_t) <= IOT_DATA_BLOCK_SIZE, "iot_block_batch bigger than IOT_DATA_BLOCK_SIZE");
#endif
_Static_assert (sizeof (iot_data_array_t) <= IOT_DATA_BLOCK_SIZE, "iot_data_array bigger than IOT_DATA_BLOCK_SIZE");
_Static_assert (sizeof (iot_typecode_t) <= IOT_DATA_BLOCK_SIZE, "iot_typecode bigger than IOT_DATA_BLOCK_SIZE");
_Static_assert (sizeof (iot_memory_block_t) <= IOT_MEMORY_BLOCK_SIZE, "iot_memory_block bigger than IOT_MEMORY_BLOCK_SIZE");
_Static_assert (sizeof (iot_data_vector_t) <= IOT_MEMORY_BLOCK_SIZE, "iot_data_vector bigger than IOT_MEMORY_BLOCK_SIZE");
_Static_assert (sizeof (iot_data_map_t) <= IOT_MEMORY_BLOCK_SIZE, "iot_data_map bigger than IOT_MEMORY_BLOCK_SIZE");
_Static_assert (sizeof (iot_data_array_t) <= IOT_MEMORY_BLOCK_SIZE, "iot_data_array bigger than IOT_MEMORY_BLOCK_SIZE");
_Static_assert (sizeof (iot_data_list_t) <= IOT_MEMORY_BLOCK_SIZE, "iot_data_list bigger than IOT_MEMORY_BLOCK_SIZE");
_Static_assert (sizeof (iot_node_t) <= IOT_MEMORY_BLOCK_SIZE, "iot_node bigger than IOT_MEMORY_BLOCK_SIZE");
_Static_assert (sizeof (iot_element_t) <= IOT_MEMORY_BLOCK_SIZE, "iot_element bigger than IOT_MEMORY_BLOCK_SIZE");
_Static_assert (sizeof (iot_data_static_t) == sizeof (iot_data_value_base_t), "iot_data_static not equal to iot_data_value_base");
_Static_assert (sizeof (iot_data_list_static_t) == sizeof (iot_data_list_t), "iot_data_list_static not equal to iot_data_list");
_Static_assert (sizeof (iot_data_struct_dummy_t) == 2 * sizeof (iot_data_static_t), "iot_data_static_t structs not aligned for iot_data_static_t");
_Static_assert (sizeof (int) == sizeof (int32_t) || sizeof (int) == sizeof (int64_t), "int not int32_t or int64_t");
_Static_assert (sizeof (unsigned) == sizeof (uint32_t) || sizeof (unsigned) == sizeof (uint64_t), "unsigned not uint32_t or uint64_t");

/* Static values for boolean and null types */

// Shared instances are const, so held in read only memory and cannot be modified (any write faults)

static const iot_data_value_base_t iot_data_true_value = { .value.bl = true, .base.hash = 1u, .base.type = IOT_DATA_BOOL, .base.element_type = IOT_DATA_INVALID, .base.key_type = IOT_DATA_INVALID, .base.constant = true };
static const iot_data_value_base_t iot_data_false_value = { .value.bl = false, .base.type = IOT_DATA_BOOL, .base.element_type = IOT_DATA_INVALID, .base.key_type = IOT_DATA_INVALID, .base.constant = true };
static const iot_data_value_base_t iot_data_null_value = { .base.type = IOT_DATA_NULL, .base.element_type = IOT_DATA_INVALID, .base.key_type = IOT_DATA_INVALID, .base.constant = true };

iot_data_t * const iot_data_true = (iot_data_t*) &iot_data_true_value.base;
iot_data_t * const iot_data_false = (iot_data_t*) &iot_data_false_value.base;
iot_data_t * const iot_data_null = (iot_data_t*) &iot_data_null_value.base;

#ifndef NDEBUG
// Whether data is one of the shared true, false and null instances, which must never be modified
static inline bool iot_data_is_shared (const iot_data_t * data)
{
  return (data == iot_data_true) || (data == iot_data_false) || (data == iot_data_null);
}
#endif

extern void iot_data_map_dump (iot_data_t * map);
extern bool iot_data_map_check (const iot_data_t * map);
extern bool iot_data_hash_check (const iot_data_t * data);
static void iot_node_free (iot_data_map_t * map, iot_node_t * node);
static iot_node_t * iot_node_next (iot_node_t * iter);
static iot_node_t * iot_node_prev (iot_node_t * iter);
static bool iot_node_add (iot_data_map_t * map, iot_data_t * key, iot_data_t * value, bool replace);
static iot_data_t * iot_node_remove (iot_data_map_t * map, const iot_data_t * key);
static iot_node_t * iot_node_find (const iot_node_t * node, const iot_data_t * key);

#ifdef IOT_DATA_CACHE
static iot_memory_block_t * iot_data_chunk_list = NULL; // Chunks never freed, so blocks remain valid until process exit
static pthread_mutex_t iot_chunk_mutex = PTHREAD_MUTEX_INITIALIZER;
#ifdef IOT_DATA_CACHE_KEY
static pthread_key_t iot_local_cache_key;
static bool iot_local_cache_key_created = false;
static _Thread_local bool iot_local_cache_registered = false;
#endif
#endif

// Float hashes use the bit pattern, as conversion to an integer is undefined for negative, NaN and out of range values.
// Zero is normalised, as -0.0 and 0.0 compare equal so must have the same hash.

static inline uint32_t iot_data_hash_f32 (float val)
{
  uint32_t bits;
  if (val == 0.0f) val = 0.0f;
  memcpy (&bits, &val, sizeof (bits));
  return bits;
}

static inline uint32_t iot_data_hash_f64 (double val)
{
  uint64_t bits;
  if (val == 0.0) val = 0.0;
  memcpy (&bits, &val, sizeof (bits));
  return (uint32_t) (bits ^ (bits >> 32));
}

static inline void iot_data_set_rehash (iot_data_t * data, bool rehash)
{
  // Relaxed as data only modified when not shared between threads. Flag checked first to avoid unnecessary atomic update.
  bool set = (atomic_load_explicit (&data->refs, memory_order_relaxed) & IOT_DATA_REHASH) != 0u;
  if (set != rehash)
  {
    if (rehash)
    {
      atomic_fetch_or_explicit (&data->refs, IOT_DATA_REHASH, memory_order_relaxed);
    }
    else
    {
      atomic_fetch_and_explicit (&data->refs, IOT_DATA_REFS_MASK, memory_order_relaxed);
    }
  }
}

// Container (list, vector and map key) hashes are the sum of mixed element hashes. Summing (rather than xor) means
// equal elements do not cancel, and allows an element to be added or removed by adding or subtracting its contribution.
// The mix (murmur3 finaliser, offset so that zero hashes contribute) spreads element hashes over all bits.

static inline uint32_t iot_data_hash_mix (uint32_t hash)
{
  hash += 0x9e3779b9u;
  hash ^= hash >> 16;
  hash *= 0x85ebca6bu;
  hash ^= hash >> 13;
  hash *= 0xc2b2ae35u;
  hash ^= hash >> 16;
  return hash;
}

static inline uint32_t iot_data_hash_element (const iot_data_t * element)
{
  return element ? iot_data_hash_mix (iot_data_hash (element)) : 0u; // Empty vector slots do not contribute
}

static inline void iot_data_hash_add (iot_data_t * container, const iot_data_t * element)
{
  container->hash += iot_data_hash_element (element);
}

static inline void iot_data_hash_remove (iot_data_t * container, const iot_data_t * element)
{
  container->hash -= iot_data_hash_element (element);
}

__attribute__((constructor)) static void iot_data_init (void);

static bool iot_data_string_cmp_fn (const iot_data_t * data, const void * arg)
{
  assert (data);
  return (arg && (data->type == IOT_DATA_STRING) && (strcmp (iot_data_string (data), (const char *) arg) == 0));
}
iot_data_cmp_fn iot_data_string_cmp = iot_data_string_cmp_fn;

bool iot_data_get_tag (const iot_data_t * data, iot_data_tag_t tag)
{
  assert (data && (tag == IOT_DATA_TAG_USER1 || tag == IOT_DATA_TAG_USER2 || tag == IOT_DATA_TAG_USER3));
  return (tag == IOT_DATA_TAG_USER1) ? data->tag1 : ((tag == IOT_DATA_TAG_USER2) ? data->tag2 : data->tag3);
}

bool iot_data_set_tag (iot_data_t * data, iot_data_tag_t tag, bool value)
{
  bool old;
  assert (data && (tag == IOT_DATA_TAG_USER1 || tag == IOT_DATA_TAG_USER2 || tag == IOT_DATA_TAG_USER3));
  assert (! iot_data_is_shared (data)); // Shared true, false and null instances cannot be modified
  if (tag == IOT_DATA_TAG_USER1)
  {
    old = data->tag1;
    data->tag1 = value;
  }
  else if (tag == IOT_DATA_TAG_USER2)
  {
    old = data->tag2;
    data->tag2 = value;
  }
  else
  {
    old = data->tag3;
    data->tag3 = value;
  }
  return old;
}

bool iot_data_alloc_heap (bool set)
{
  bool old = iot_data_alloc_from_heap;
  iot_data_alloc_from_heap = set;
  return old;
}

#ifdef IOT_DATA_CACHE

// The shared cache is a lock free stack of batches of blocks, so that a thread local cache is refilled or drained with
// a single atomic operation. Blocks within a batch are linked by next, and the batch header is held in the first block.

static void iot_data_cache_push_batch (iot_block_t * first, uint32_t count)
{
  iot_block_batch_t * batch = (iot_block_batch_t*) first;
  iot_cache_head_t orig = atomic_load (&iot_data_cache_head);
  iot_cache_head_t next;
  batch->count = count;
  while (true)
  {
    batch->batch = (iot_block_batch_t*) orig.node;
    next.node = first;
    next.tag = orig.tag + 1; // There is a 2^32 (or 2^64) chance this wraps around while the thread is sleeping and cause a problem
    if (atomic_compare_exchange_weak (&iot_data_cache_head, &orig, next)) break;
    cpu_relax ();
  }
}

static iot_block_t * iot_data_cache_pop_batch (uint32_t * count)
{
  iot_cache_head_t next;
  iot_cache_head_t orig = atomic_load (&iot_data_cache_head);
  while (true)
  {
    if (orig.node == NULL) return NULL; // Cache empty
    next.node = (iot_block_t*) ((iot_block_batch_t*) orig.node)->batch; // Block memory never freed, so always readable
    next.tag = orig.tag + 1;
    if (atomic_compare_exchange_weak (&iot_data_cache_head, &orig, next)) break;
    cpu_relax ();
  }
  *count = ((iot_block_batch_t*) orig.node)->count;
  return orig.node;
}

// Split a chain of blocks after count blocks, returning the remainder of the chain

static iot_block_t * iot_block_chain_split (iot_block_t * first, uint32_t count)
{
  iot_block_t * last = first;
  while (--count && last->next) last = last->next;
  iot_block_t * rest = last->next;
  last->next = NULL;
  return rest;
}

// Push a chain of blocks onto the shared cache, in batches

static void iot_data_cache_push_chain (iot_block_t * chain, uint32_t count)
{
  while (chain)
  {
    uint32_t batch = (count < IOT_BATCH_SIZE) ? count : IOT_BATCH_SIZE;
    iot_block_t * rest = iot_block_chain_split (chain, batch);
    iot_data_cache_push_batch (chain, batch);
    chain = rest;
    count -= batch;
  }
}

#ifdef IOT_DATA_CACHE_KEY
static void iot_local_cache_release (void * arg)
{
  // Thread exit, return thread local cache to shared cache
  (void) arg;
  iot_data_cache_push_chain (iot_local_cache_head, iot_local_cache_count);
  iot_local_cache_head = NULL;
  iot_local_cache_count = 0;
  iot_local_cache_registered = false; // Re-register if thread frees data in a subsequent destructor
}

static inline void iot_local_cache_register (void)
{
  if (! iot_local_cache_registered && iot_local_cache_key_created)
  {
    iot_local_cache_registered = true;
    pthread_setspecific (iot_local_cache_key, &iot_local_cache_registered); // Any non NULL value, so destructor called
  }
}
#else
#define iot_local_cache_register()
#endif

static void iot_data_expand_pool (void)
{
  pthread_mutex_lock (&iot_chunk_mutex);

  iot_memory_block_t * chunk = calloc (1, IOT_MEMORY_BLOCK_SIZE);
  chunk->next = iot_data_chunk_list;
  iot_data_chunk_list = chunk;

  // Link chunk blocks into a chain, then push in batches
  uint8_t * iter = (uint8_t*) chunk->chunks;
  for (unsigned i = 0; i < IOT_DATA_BLOCKS; i++)
  {
    ((iot_block_t*) iter)->next = (i + 1u < IOT_DATA_BLOCKS) ? (iot_block_t*) (iter + IOT_DATA_BLOCK_SIZE) : NULL;
    iter += IOT_DATA_BLOCK_SIZE;
  }
  iot_data_cache_push_chain ((iot_block_t*) chunk->chunks, IOT_DATA_BLOCKS);
  pthread_mutex_unlock (&iot_chunk_mutex);
}

static void iot_local_cache_refill (void)
{
  // Only called when thread local cache empty
  uint32_t count = 0u;
  iot_local_cache_register ();
  iot_block_t * batch = iot_data_cache_pop_batch (&count);
  if (! batch)
  {
    iot_data_expand_pool ();
    batch = iot_data_cache_pop_batch (&count);
  }
  if (batch)
  {
    iot_local_cache_head = batch;
    iot_local_cache_count = count;
  }
}

static void iot_local_cache_drain (void)
{
  iot_block_t * batch = iot_local_cache_head;
  iot_local_cache_head = iot_block_chain_split (batch, IOT_BATCH_SIZE);
  iot_local_cache_count -= IOT_BATCH_SIZE;
  iot_data_cache_push_batch (batch, IOT_BATCH_SIZE);
}
#endif

uint32_t iot_data_type_size (iot_data_type_t type)
{
  return (type <= IOT_DATA_BINARY) ? iot_data_type_sizes[type] : 0u;
}

extern uint32_t iot_data_block_size (void)
{
  return IOT_DATA_BLOCK_SIZE;
}

static inline void * iot_data_alloc_block (void)
{
#ifdef IOT_DATA_CACHE
  void * ptr = NULL;
  bool from_cache = false;
  // Check thread_local cache first
  if (iot_local_cache_head)
  {
    ptr = iot_local_cache_head;
    iot_local_cache_head = iot_local_cache_head->next;
    iot_local_cache_count--;
    from_cache = true;
  }
  else // Try (slower) shared cache
  {
    iot_local_cache_refill ();
    if (iot_local_cache_head)
    {
      ptr = iot_local_cache_head;
      iot_local_cache_head = iot_local_cache_head->next;
      iot_local_cache_count--;
      from_cache = true;
    }
    else
    {
      ptr = calloc (1, IOT_DATA_BLOCK_SIZE);
    }
  }
  if (from_cache && ptr)
  {
    memset (ptr, 0, IOT_DATA_BLOCK_SIZE);
  }
  return ptr;
#else
  return calloc (1, IOT_DATA_BLOCK_SIZE);
#endif
}

extern void * iot_data_block_alloc (size_t size)
{
  if (size > IOT_DATA_BLOCK_SIZE) return NULL;
  if (iot_data_alloc_from_heap) return calloc (1, IOT_DATA_BLOCK_SIZE);

  return iot_data_alloc_block ();
}

extern void iot_data_block_free (void * ptr)
{
#ifdef IOT_DATA_CACHE
  if (ptr)
  {
    iot_block_t *block = (iot_block_t *)ptr;
    iot_local_cache_register ();
    block->next = iot_local_cache_head;
    iot_local_cache_head = block;
    iot_local_cache_count++;

    if (iot_local_cache_count >= IOT_LOCAL_CACHE_LIMIT)
    {
      iot_local_cache_drain ();
    }
  }
#else
  free (ptr);
#endif
}


// Full hash calculation for container and array types

static uint32_t iot_data_hash_calc (const iot_data_t * da)
{
  uint32_t hash = 0u;
  switch (da->type)
  {
    case IOT_DATA_LIST:
    case IOT_DATA_VECTOR:
    {
      iot_data_iter_t iter;
      iot_data_iter (da, &iter);
      while (iot_data_iter_next (&iter))
      {
        hash += iot_data_hash_element (iot_data_iter_value (&iter));
      }
      break;
    }
    case IOT_DATA_ARRAY:
    case IOT_DATA_BINARY:
    {
      const iot_data_array_t * array = (iot_data_array_t *) da;
      hash = array->data ? iot_hash_data (array->data, iot_data_array_size (da)) : 0;
      break;
    }
    case IOT_DATA_MAP:
    {
      iot_data_map_iter_t iter;
      iot_data_map_iter (da, &iter);
      while (iot_data_map_iter_next (&iter))
      {
        hash += iot_data_hash_element (iot_data_map_iter_key (&iter));
      }
      break;
    }
    default:
      assert (false);
      break;
  }
  return hash;
}

uint32_t iot_data_hash (const iot_data_t * data)
{
  if (data == NULL) return 0u;
  iot_data_t * da = (iot_data_t*) data;
  // Hash accessed atomically, as threads may concurrently publish it. All publish the same value, so no lock is needed.
  if (! (atomic_load_explicit (&da->refs, memory_order_acquire) & IOT_DATA_REHASH)) return __atomic_load_n (&da->hash, __ATOMIC_RELAXED);

  // Lazy hash calculation. As data may be shared between threads, calculate locally and only then publish
  uint32_t hash = iot_data_hash_calc (da);
  __atomic_store_n (&da->hash, hash, __ATOMIC_RELAXED);
  atomic_fetch_and_explicit (&da->refs, IOT_DATA_REFS_MASK, memory_order_release);
  return hash;
}

static inline void iot_element_free (iot_element_t * element)
{
  element->heap ? free (element) : iot_data_block_free (element);
}

static inline iot_element_t * iot_element_alloc (void)
{
  iot_element_t * element = iot_data_alloc_from_heap ? calloc (1, IOT_DATA_BLOCK_SIZE) : iot_data_alloc_block ();
  element->heap = iot_data_alloc_from_heap;
  return element;
}

static inline void iot_data_block_free_data (iot_data_t * data)
{
  (data->heap) ? free (data) : iot_data_block_free (data);
}

static void iot_data_block_init (iot_data_t * data, iot_data_type_t type)
{
  data->refs = 1u;
  data->type = type;
  data->element_type = (type >= IOT_DATA_ARRAY && type <= IOT_DATA_MAP) ? IOT_DATA_MULTI : IOT_DATA_INVALID;
  data->key_type = (type == IOT_DATA_MAP) ? IOT_DATA_MULTI : IOT_DATA_INVALID;
}

static void * iot_data_block_alloc_data (iot_data_type_t type)
{
  iot_data_t * data = iot_data_alloc_from_heap ? calloc (1, IOT_DATA_BLOCK_SIZE) : iot_data_alloc_block ();
  data->heap = iot_data_alloc_from_heap;
  data->composed = IOT_DATA_IS_COMPOSED_TYPE (type);
  iot_data_block_init (data, type);
  return data;
}

static inline iot_data_value_t * iot_data_value_alloc (iot_data_type_t type, iot_data_ownership_t own)
{
  iot_data_value_t * val = iot_data_block_alloc_data (type);
  val->base.release = (own != IOT_DATA_REF);
  return val;
}

static void iot_data_init (void)
{
#ifdef IOT_DEBUG_SIZE
  printf ("sizeof (iot_data_t): %zu\n", sizeof (iot_data_t));
  printf ("sizeof (iot_data_value_t): %zu\n", sizeof (iot_data_value_t));
  printf ("sizeof (iot_data_map_t): %zu\n", sizeof (iot_data_map_t));
  printf ("sizeof (iot_node_t): %zu\n", sizeof (iot_node_t));
  printf ("sizeof (iot_element_t): %zu\n", sizeof (iot_element_t));
  printf ("sizeof (iot_data_vector_t): %zu\n", sizeof (iot_data_vector_t));
  printf ("sizeof (iot_data_array_t): %zu\n", sizeof (iot_data_array_t));
  printf ("sizeof (iot_data_list_t): %zu\n", sizeof (iot_data_list_t));
  printf ("sizeof (iot_data_pointer_t): %zu\n", sizeof (iot_data_pointer_t));
  printf ("sizeof (iot_typecode_t): %zu\n", sizeof (iot_typecode_t));
  printf ("sizeof (iot_data_value_base_t): %zu\n", sizeof (iot_data_value_base_t));
  printf ("sizeof (iot_data_static_t): %zu\n", sizeof (iot_data_static_t));
  printf ("sizeof (iot_data_list_static_t): %zu\n", sizeof (iot_data_list_static_t));
  printf ("IOT_DATA_BLOCK_SIZE: %zu IOT_DATA_BLOCKS: %zu\n", IOT_DATA_BLOCK_SIZE, IOT_DATA_BLOCKS);
  printf ("IOT_DATA_VALUE_BUFF_SIZE: %zu\n", IOT_DATA_VALUE_BUFF_SIZE);
#endif
#ifdef IOT_DATA_CACHE_KEY
  iot_local_cache_key_created = (pthread_key_create (&iot_local_cache_key, iot_local_cache_release) == 0);
#endif
#ifdef IOT_DATA_CACHE
  iot_data_block_free (iot_data_alloc_block ());
#endif
  iot_data_alloc_const_pointer (&iot_data_order, &iot_data_order);
  const char ** str = iot_data_const_strings;
  iot_data_static_t * ptr = (iot_data_static_t*) &iot_data_consts;
  while (*str) iot_data_alloc_const_string (ptr++, *str++);
}

iot_data_t * iot_data_add_ref (const iot_data_t * data)
{
  if (data && !data->constant) atomic_fetch_add (&((iot_data_t*) data)->refs, 1u);
  return (iot_data_t*) data;
}

uint32_t iot_data_ref_count (const iot_data_t * data)
{
  return data ? (atomic_load (&data->refs) & IOT_DATA_REFS_MASK) : 0u;
}

iot_data_type_t iot_data_name_type (const char * name)
{
  iot_data_type_t type = 0;
  while (type < IOT_DATA_INVALID)
  {
    if (strcasecmp (name, iot_data_type_names[type]) == 0) break;
    type++;
  }
  return type;
}

const char * iot_data_type_string (iot_data_type_t type)
{
  return iot_data_type_names[(type > IOT_DATA_INVALID) ? IOT_DATA_INVALID : type];
}

const char * iot_data_type_name (const iot_data_t * data)
{
  assert (data);
  return iot_data_type_string (data->type);
}

extern void iot_data_set_metadata (iot_data_t * data, iot_data_t * metadata, const iot_data_t * key)
{
  assert (! (data && iot_data_is_shared (data))); // Shared true, false and null instances cannot be modified
  if (data && metadata && key && !data->constant) // Constant data may be shared and is never freed
  {
    if (data->base.meta == NULL) data->base.meta = iot_data_alloc_map (IOT_DATA_MULTI);
    iot_data_map_add (data->base.meta, iot_data_add_ref (key), metadata);
  }
  else
  {
    iot_data_free (metadata);
  }
}

extern const iot_data_t * iot_data_get_metadata (const iot_data_t * data, const iot_data_t * key)
{
  return (data && data->base.meta && key) ? iot_data_map_get (data->base.meta, key): NULL;
}

static bool iot_data_cast_val (const iot_data_union_t in, void * out, iot_data_type_t in_type, iot_data_type_t out_type)
{
#define VALUE() (dfloat ? uval.f64 : (usign ? (double) uval.ui64 : (double) uval.i64))
#define CAST(T) (*((T*) out) = dfloat ? (T) uval.f64 : (usign ? (T) uval.ui64 : (T) uval.i64))

  static const double max_vals[IOT_DATA_FLOAT64] = { INT8_MAX, UINT8_MAX, INT16_MAX, UINT16_MAX, INT32_MAX, UINT32_MAX, INT64_MAX, UINT64_MAX, FLT_MAX };
  static const double min_vals[IOT_DATA_FLOAT64] = { INT8_MIN, 0.0f, INT16_MIN, 0.0f, INT32_MIN, 0.0f, INT64_MIN, 0.0f , -FLT_MAX };
  static const uint64_t int_max_vals[IOT_DATA_FLOAT32] = { INT8_MAX, UINT8_MAX, INT16_MAX, UINT16_MAX, INT32_MAX, UINT32_MAX, INT64_MAX, UINT64_MAX };
  static const int64_t int_min_vals[IOT_DATA_FLOAT32] = { INT8_MIN, 0, INT16_MIN, 0, INT32_MIN, 0, INT64_MIN, 0 };

  bool usign = (in_type == IOT_DATA_UINT64) || (in_type == IOT_DATA_BOOL);
  bool dfloat = (in_type <= IOT_DATA_UINT32) || (in_type == IOT_DATA_FLOAT32) || (in_type == IOT_DATA_FLOAT64);
  iot_data_union_t uval;

  if ((in_type > IOT_DATA_BOOL) || (out_type > IOT_DATA_BOOL)) return false;

  // Cast up data value, note all integer types apart from 64 bit integers can be represented completely as a double (f64)
  switch (in_type)
  {
    case IOT_DATA_INT8: uval.f64 = in.i8; break;
    case IOT_DATA_UINT8: uval.f64 = in.ui8; break;
    case IOT_DATA_INT16: uval.f64 = in.i16; break;
    case IOT_DATA_UINT16: uval.f64 = in.ui16; break;
    case IOT_DATA_INT32: uval.f64 = in.i32; break;
    case IOT_DATA_UINT32: uval.f64 = in.ui32; break;
    case IOT_DATA_INT64: uval.i64 = in.i64; break;
    case IOT_DATA_UINT64: uval.ui64 = in.ui64; break;
    case IOT_DATA_FLOAT32: uval.f64 = in.f32; break;
    case IOT_DATA_FLOAT64: uval.f64 = in.f64; break;
    default: uval.ui64 = in.bl ? 1u : 0u; break;
  }
  // Check value within max/min for target type
  if (out_type < IOT_DATA_FLOAT32) // Integer target type
  {
    if (dfloat)
    {
      if (isnan (uval.f64) || (uval.f64 < min_vals[out_type])) return false;
      // 64 bit integer maximums are not exactly representable as doubles, so compare against max + 1 (2^63 or 2^64)
      if ((out_type >= IOT_DATA_INT64) ? (uval.f64 >= max_vals[out_type]) : (uval.f64 > max_vals[out_type])) return false;
    }
    else if (usign)
    {
      if (uval.ui64 > int_max_vals[out_type]) return false;
    }
    else if ((uval.i64 < int_min_vals[out_type]) || ((uval.i64 > 0) && ((uint64_t) uval.i64 > int_max_vals[out_type])))
    {
      return false;
    }
  }
  else if ((out_type == IOT_DATA_FLOAT32) && (VALUE () > max_vals[out_type] || VALUE () < min_vals[out_type]))
  {
    return false;
  }

  // Cast to target type
  switch (out_type)
  {
    case IOT_DATA_INT8: CAST (int8_t); break;
    case IOT_DATA_UINT8: CAST (uint8_t); break;
    case IOT_DATA_INT16: CAST (int16_t); break;
    case IOT_DATA_UINT16: CAST (uint16_t); break;
    case IOT_DATA_INT32: CAST (int32_t); break;
    case IOT_DATA_UINT32: CAST (uint32_t); break;
    case IOT_DATA_INT64: CAST (int64_t); break;
    case IOT_DATA_UINT64: CAST (uint64_t); break;
    case IOT_DATA_FLOAT32: CAST (float); break;
    case IOT_DATA_FLOAT64: CAST (double); break;
    default: CAST (bool); break;
  }
  return true;
#undef CAST
#undef VALUE
}

static int iot_data_cmp (const iot_data_t * v1, const iot_data_t * v2, bool by_value)
{
  if (v1 == v2) return 0;
  if (v1 == NULL || v2 == NULL) return (v1 == NULL) ? -1 : 1;
  assert (v1->type <= IOT_DATA_MAP && v2->type <= IOT_DATA_MAP);
  if (v1->type != v2->type)
  {
    if (by_value && ((IOT_DATA_IS_INT_TYPE (v1->type) && IOT_DATA_IS_INT_TYPE (v2->type)) || (IOT_DATA_IS_FLOAT_TYPE (v1->type) && IOT_DATA_IS_FLOAT_TYPE (v2->type))))
    {
      iot_data_union_t uv1 = { .ui64 = 0 };
      iot_data_union_t uv2 = { .ui64 = 0 };
      if (IOT_DATA_IS_FLOAT_TYPE (v1->type))
      {
        iot_data_cast_val (((const iot_data_value_t *) v1)->value, &uv1, v1->type, IOT_DATA_FLOAT64);
        iot_data_cast_val (((const iot_data_value_t *) v2)->value, &uv2, v2->type, IOT_DATA_FLOAT64);
        return (uv1.f64 == uv2.f64) ? 0 : ((uv1.f64 < uv2.f64) ? -1 : 1);
      }
      iot_data_cast_val (((const iot_data_value_t *) v1)->value, &uv1, v1->type, IOT_DATA_IS_SIGNED_TYPE (v1->type) ? IOT_DATA_INT64 : IOT_DATA_UINT64);
      iot_data_cast_val (((const iot_data_value_t *) v2)->value, &uv2, v2->type, IOT_DATA_IS_SIGNED_TYPE (v2->type) ? IOT_DATA_INT64 : IOT_DATA_UINT64);
      if (IOT_DATA_IS_SIGNED_TYPE (v1->type))
      {
        if (IOT_DATA_IS_SIGNED_TYPE (v2->type)) return (uv1.i64 == uv2.i64) ? 0 : ((uv1.i64 < uv2.i64) ? -1 : 1);
        if (uv1.i64 < 0) return -1; // Negative signed value always less than unsigned value
        return ((uint64_t) uv1.i64 == uv2.ui64) ? 0 : (((uint64_t) uv1.i64 < uv2.ui64) ? -1 : 1);
      }
      if (IOT_DATA_IS_SIGNED_TYPE (v2->type))
      {
        if (uv2.i64 < 0) return 1; // Unsigned value always greater than negative signed value
        return (uv1.ui64 == (uint64_t) uv2.i64) ? 0 : ((uv1.ui64 < (uint64_t) uv2.i64) ? -1 : 1);
      }
      return (uv1.ui64 == uv2.ui64) ? 0 : ((uv1.ui64 < uv2.ui64) ? -1 : 1);
    }
    return (v1->type < v2->type) ? -1 : 1;
  }

  switch (v1->type)
  {
    case IOT_DATA_INT8:
      return (((const iot_data_value_t *) v1)->value.i8 == ((const iot_data_value_t *) v2)->value.i8) ? 0 :
        (((const iot_data_value_t *) v1)->value.i8 < ((const iot_data_value_t *) v2)->value.i8) ? -1 : 1;
    case IOT_DATA_UINT8:
      return (((const iot_data_value_t *) v1)->value.ui8 == ((const iot_data_value_t *) v2)->value.ui8) ? 0 :
        (((const iot_data_value_t *) v1)->value.ui8 < ((const iot_data_value_t *) v2)->value.ui8) ? -1 : 1;
    case IOT_DATA_INT16:
      return (((const iot_data_value_t *) v1)->value.i16 == ((const iot_data_value_t *) v2)->value.i16) ? 0 :
        (((const iot_data_value_t *) v1)->value.i16 < ((const iot_data_value_t *) v2)->value.i16) ? -1 : 1;
    case IOT_DATA_UINT16:
      return (((const iot_data_value_t *) v1)->value.ui16 == ((const iot_data_value_t *) v2)->value.ui16) ? 0 :
        (((const iot_data_value_t *) v1)->value.ui16 < ((const iot_data_value_t *) v2)->value.ui16) ? -1 : 1;
    case IOT_DATA_INT32:
      return (((const iot_data_value_t *) v1)->value.i32 == ((const iot_data_value_t *) v2)->value.i32) ? 0 :
        (((const iot_data_value_t *) v1)->value.i32 < ((const iot_data_value_t *) v2)->value.i32) ? -1 : 1;
    case IOT_DATA_UINT32:
      return (((const iot_data_value_t *) v1)->value.ui32 == ((const iot_data_value_t *) v2)->value.ui32) ? 0 :
        (((const iot_data_value_t *) v1)->value.ui32 < ((const iot_data_value_t *) v2)->value.ui32) ? -1 : 1;
    case IOT_DATA_INT64:
      return (((const iot_data_value_t *) v1)->value.i64 == ((const iot_data_value_t *) v2)->value.i64) ? 0 :
        (((const iot_data_value_t *) v1)->value.i64 < ((const iot_data_value_t *) v2)->value.i64) ? -1 : 1;
    case IOT_DATA_UINT64:
      return (((const iot_data_value_t*) v1)->value.ui64 == ((const iot_data_value_t*) v2)->value.ui64) ? 0 :
        (((const iot_data_value_t*) v1)->value.ui64 < ((const iot_data_value_t*) v2)->value.ui64) ? -1 : 1;
    case IOT_DATA_FLOAT32:
      return (((const iot_data_value_t *) v1)->value.f32 == ((const iot_data_value_t *) v2)->value.f32) ? 0 :
        (((const iot_data_value_t *) v1)->value.f32 < ((const iot_data_value_t *) v2)->value.f32) ? -1 : 1;
    case IOT_DATA_FLOAT64:
      return (((const iot_data_value_t *) v1)->value.f64 == ((const iot_data_value_t *) v2)->value.f64) ? 0 :
        (((const iot_data_value_t *) v1)->value.f64 < ((const iot_data_value_t *) v2)->value.f64) ? -1 : 1;
    case IOT_DATA_BOOL:
      return (((const iot_data_value_t*) v1)->value.bl == ((const iot_data_value_t*) v2)->value.bl) ? 0 :
        (((const iot_data_value_t*) v1)->value.bl) ? 1 : -1;
    case IOT_DATA_POINTER:
      return (((const iot_data_pointer_t*) v1)->value == ((const iot_data_pointer_t*) v2)->value) ? 0 :
        (((const iot_data_pointer_t*) v1)->value < ((const iot_data_pointer_t*) v2)->value) ? -1 : 1;
    case IOT_DATA_STRING:
      return (((const iot_data_value_t*) v1)->value.str == ((const iot_data_value_t*) v2)->value.str) ? 0 :
        strcmp (((const iot_data_value_t*) v1)->value.str, ((const iot_data_value_t*) v2)->value.str);
    case IOT_DATA_NULL: return 0;
    case IOT_DATA_BINARY:
    case IOT_DATA_ARRAY:
    {
      const iot_data_array_t * a1 = (const iot_data_array_t*) v1;
      const iot_data_array_t * a2 = (const iot_data_array_t*) v2;
      if (a1->length != a2->length) return a1->length < a2->length ? -1 : 1;
      if (v1->element_type != v2->element_type) return v1->element_type < v2->element_type ? -1 : 1;
      return a1->length ? memcmp (a1->data, a2->data, a1->length * iot_data_type_sizes[a1->base.element_type]) : 0; // Data NULL if empty
    }
    case IOT_DATA_VECTOR:
    {
      int ret = 0;
      uint32_t size1 = ((const iot_data_vector_t*) v1)->size;
      uint32_t size2 = ((const iot_data_vector_t*) v2)->size;
      if (size1 != size2) return size1 < size2 ? -1 : 1;
      uint32_t hash1 = iot_data_hash (v1);
      uint32_t hash2 = iot_data_hash (v2);
      if (hash1 != hash2) return hash1 < hash2 ? -1 : 1;
      iot_data_vector_iter_t iter1;
      iot_data_vector_iter_t iter2;
      iot_data_vector_iter (v1, &iter1);
      iot_data_vector_iter (v2, &iter2);
      while (iot_data_vector_iter_next (&iter1))
      {
        iot_data_vector_iter_next (&iter2);
        ret = iot_data_cmp (iot_data_vector_iter_value (&iter1), iot_data_vector_iter_value (&iter2), by_value);
        if (ret != 0) break;
      }
      return ret;
    }
    case IOT_DATA_LIST:
    {
      int ret = 0;
      uint32_t len1 = iot_data_list_length (v1);
      uint32_t len2 = iot_data_list_length (v2);
      if (len1 != len2) return len1 < len2 ? -1 : 1;
      uint32_t hash1 = iot_data_hash (v1);
      uint32_t hash2 = iot_data_hash (v2);
      if (hash1 != hash2) return hash1 < hash2 ? -1 : 1;
      iot_data_list_iter_t iter1;
      iot_data_list_iter_t iter2;
      iot_data_list_iter (v1, &iter1);
      iot_data_list_iter (v2, &iter2);
      while (iot_data_list_iter_next (&iter1))
      {
        iot_data_list_iter_next (&iter2);
        ret = iot_data_cmp (iot_data_list_iter_value (&iter1), iot_data_list_iter_value (&iter2), by_value);
        if (ret != 0) break;
      }
      return ret;
    }
    case IOT_DATA_MAP:
    {
      int ret = 0;
      uint32_t size1 = ((const iot_data_map_t*) v1)->size;
      uint32_t size2 = ((const iot_data_map_t*) v2)->size;
      if (size1 != size2) return size1 < size2 ? -1 : 1;
      uint32_t hash1 = iot_data_hash (v1);
      uint32_t hash2 = iot_data_hash (v2);
      if (hash1 != hash2) return hash1 < hash2 ? -1 : 1;
      iot_data_map_iter_t iter1;
      iot_data_map_iter_t iter2;
      iot_data_map_iter (v1, &iter1);
      iot_data_map_iter (v2, &iter2);
      while (iot_data_map_iter_next (&iter1))
      {
        iot_data_map_iter_next (&iter2);
        ret = iot_data_cmp (iot_data_map_iter_key (&iter1), iot_data_map_iter_key (&iter2), by_value);
        if (ret != 0) break;
        ret = iot_data_cmp (iot_data_map_iter_value (&iter1), iot_data_map_iter_value (&iter2), by_value);
        if (ret != 0) break;
      }
      return ret;
    }
    default: break;
  }
  assert (0);
  return -2;
}

int iot_data_compare (const iot_data_t * data1, const iot_data_t * data2)
{
  return (iot_data_cmp (data1, data2, false));
}

int iot_data_compare_value (const iot_data_t * data1, const iot_data_t * data2)
{
  return (iot_data_cmp (data1, data2, true));
}

bool iot_data_equal (const iot_data_t * v1, const iot_data_t * v2)
{
  return ((iot_data_hash (v1) == iot_data_hash (v2)) && (iot_data_cmp (v1, v2, false) == 0));
}

bool iot_data_bounded_equal (const iot_data_t * data1, const iot_data_t * data2, float bound)
{
  assert (bound >= 0.0f);
  bool eq = false;
  if (data1 && data2 && (data2->type == data1->type) && (data1->type <= IOT_DATA_FLOAT64))
  {
    const iot_data_union_t * v1 = &((const iot_data_value_t *) data1)->value;
    const iot_data_union_t * v2 = &((const iot_data_value_t *) data2)->value;
    if (data1->type == IOT_DATA_INT64 || data1->type == IOT_DATA_UINT64) // Not exactly representable as double, so difference calculated as integer
    {
      bool sign = (data1->type == IOT_DATA_INT64);
      bool gt = sign ? (v1->i64 > v2->i64) : (v1->ui64 > v2->ui64);
      uint64_t diff = gt ? (v1->ui64 - v2->ui64) : (v2->ui64 - v1->ui64); // Two's complement difference is exact for signed values
      eq = (double) diff <= bound;
    }
    else
    {
      double d1 = 0.0;
      double d2 = 0.0;
      iot_data_cast (data1, IOT_DATA_FLOAT64, &d1);
      iot_data_cast (data2, IOT_DATA_FLOAT64, &d2);
      eq = fabs (d1 - d2) <= bound;
    }
  }
  else
  {
    eq = iot_data_equal (data1, data2);
  }
  return eq;
}

bool iot_data_equal_value (const iot_data_t * data1, const iot_data_t * data2)
{
  return (iot_data_cmp (data1, data2, true) == 0);
}

bool iot_data_cast (const iot_data_t * data, iot_data_type_t type, void * val)
{
  assert (data && val);
  return iot_data_cast_val (((const iot_data_value_t *) data)->value, val, data->type, type);
}

static iot_data_t * iot_data_alloc_union (iot_data_union_t val, iot_data_type_t type)
{
  switch (type)
  {
    case IOT_DATA_INT8: return iot_data_alloc_i8 (val.i8);
    case IOT_DATA_UINT8: return iot_data_alloc_ui8 (val.ui8);
    case IOT_DATA_INT16: return iot_data_alloc_i16 (val.i16);
    case IOT_DATA_UINT16: return iot_data_alloc_ui16 (val.ui16);
    case IOT_DATA_INT32: return iot_data_alloc_i32 (val.i32);
    case IOT_DATA_UINT32: return iot_data_alloc_ui32 (val.ui32);
    case IOT_DATA_INT64: return iot_data_alloc_i64 (val.i64);
    case IOT_DATA_UINT64: return iot_data_alloc_ui64 (val.ui64);
    case IOT_DATA_FLOAT32: return iot_data_alloc_f32 (val.f32);
    case IOT_DATA_FLOAT64: return iot_data_alloc_f64 (val.f64);
    case IOT_DATA_BOOL: return iot_data_alloc_bool (val.bl);
    default: return NULL;
  }
}

iot_data_t * iot_data_transform (const iot_data_t * data, iot_data_type_t type)
{
  assert (data);
  iot_data_union_t out = { .ui64 = 0 }; // Largest member, so all zeroed
  if (data->type == type) return iot_data_add_ref (data);
  return iot_data_cast_val (((const iot_data_value_t*) data)->value, &out, data->type, type) ? iot_data_alloc_union (out, type) : NULL;
}

// Cast array elements into a buffer of the given type. Elements that cannot be cast are dropped, or if strict,
// casting stops at the first. Returns the number of elements written.

static uint32_t iot_data_array_cast_to (const iot_data_array_t * array, iot_data_type_t type, uint8_t * out, bool strict)
{
  iot_data_type_t atype = array->base.element_type;
  uint32_t asize = iot_data_type_sizes[atype];
  uint32_t esize = iot_data_type_sizes[type];
  uint32_t count = 0u;
  if (atype == type)
  {
    if (array->length) memcpy (out, array->data, array->length * esize);
    return array->length;
  }
  for (uint32_t i = 0; i < array->length; i++)
  {
    iot_data_union_t element; // Copied as array elements are only aligned for their own type
    memcpy (&element, (const uint8_t*) array->data + i * asize, asize);
    if (iot_data_cast_val (element, out + count * esize, atype, type)) count++;
    else if (strict) break;
  }
  return count;
}

iot_data_t * iot_data_array_transform (const iot_data_t * array, iot_data_type_t type)
{
  assert (array && (array->type == IOT_DATA_ARRAY) && (type <= IOT_DATA_BOOL));
  uint32_t len = iot_data_array_length (array);
  void * data = NULL;
  uint32_t asize = 0u;

  if (len)
  {
    data = calloc (len, iot_data_type_sizes[type]);
    asize = iot_data_array_cast_to ((const iot_data_array_t*) array, type, data, false);
    if (asize == 0)
    {
      free (data);
      data = NULL;
    }
  }
  return iot_data_alloc_array (data, asize, type, IOT_DATA_TAKE);
}

iot_data_t * iot_data_alloc_map (iot_data_type_t key_type)
{
  assert (key_type != IOT_DATA_NULL);
  iot_data_map_t * map = iot_data_block_alloc_data (IOT_DATA_MAP);
  map->base.key_type = key_type;
  return (iot_data_t*) map;
}

iot_data_t * iot_data_alloc_typed_map (iot_data_type_t key_type, iot_data_type_t element_type)
{
  iot_data_t * map = iot_data_alloc_map (key_type);
  map->element_type = element_type;
  return map;
}

iot_data_type_t iot_data_map_type (const iot_data_t * map)
{
  assert (map);
  return map->element_type;
}

iot_data_t * iot_data_alloc_vector (uint32_t size)
{
  iot_data_vector_t * vector = iot_data_block_alloc_data (IOT_DATA_VECTOR);
  if (size)
  {
    vector->size = size;
    vector->values = calloc (size, sizeof (iot_data_t *));
  }
  return (iot_data_t*) vector;
}

iot_data_t * iot_data_alloc_typed_vector (uint32_t size, iot_data_type_t element_type)
{
  iot_data_t * vector = iot_data_alloc_vector (size);
  vector->element_type = element_type;
  return vector;
}

iot_data_type_t iot_data_vector_type (const iot_data_t * vector)
{
  assert (vector);
  return vector->element_type;
}

iot_data_t * iot_data_alloc_pointer (void * ptr, iot_data_free_fn free_fn)
{
  iot_data_pointer_t * pointer = iot_data_block_alloc_data (IOT_DATA_POINTER);
  pointer->free_fn = free_fn;
  pointer->value = ptr;
  pointer->base.hash = (uint32_t) (intptr_t) ptr;
  return (iot_data_t*) pointer;
}

iot_data_t * iot_data_alloc_list (void)
{
  return (iot_data_t*) iot_data_block_alloc_data (IOT_DATA_LIST);
}

iot_data_t * iot_data_alloc_const_list (iot_data_list_static_t * data)
{
  iot_data_list_t * val = (iot_data_list_t*) data;
  memset (data, 0, sizeof (*data));
  iot_data_block_init (&val->base, IOT_DATA_LIST);
  val->base.composed = true;
  val->base.constant = true;
  return (iot_data_t*) val;
}

iot_data_t * iot_data_alloc_typed_list (iot_data_type_t element_type)
{
  iot_data_t * list = iot_data_block_alloc_data (IOT_DATA_LIST);
  list->element_type = element_type;
  return list;
}

iot_data_type_t iot_data_list_type (const iot_data_t * list)
{
  assert (list && (list->type == IOT_DATA_LIST));
  return list->element_type;
}

uint32_t iot_data_list_length (const iot_data_t * list)
{
  assert (list && (list->type == IOT_DATA_LIST));
  const iot_data_list_t * impl = (const iot_data_list_t*) list;
  return impl->head ? impl->head->length : 0;
}

static iot_element_t * iot_data_list_find_element (const iot_data_list_t * list, iot_data_cmp_fn cmp, const void * arg)
{
  assert (list && cmp);
  iot_element_t * iter = list->tail;
  while (iter)
  {
    if (cmp (iter->value, arg)) break;
    iter = iter->next;
  }
  return iter;
}

const iot_data_t * iot_data_list_find (const iot_data_t * list, iot_data_cmp_fn cmp, const void * arg)
{
  const iot_element_t * element = iot_data_list_find_element ((const iot_data_list_t*) list, cmp, arg);
  return element ? element->value : NULL;
}

static void iot_data_list_remove_element (iot_data_list_t * list, iot_element_t * element)
{
  iot_data_t * value = element->value;
  if (element == list->head) // Remove from head of list
  {
    iot_data_list_head_pop ((iot_data_t*) list);
  }
  else if (element == list->tail) // Remove from tail of list
  {
    iot_data_list_tail_pop ((iot_data_t*) list);
  }
  else // Remove from middle of list
  {
    element->next->prev = element->prev;
    element->prev->next = element->next;
    list->head->length--;
    iot_data_hash_remove (&list->base, value);
    iot_element_free (element);
  }
  iot_data_free (value);
}

extern bool iot_data_list_remove (iot_data_t * list, iot_data_cmp_fn cmp, const void * arg)
{
  assert (list && cmp);
  iot_data_list_t * impl = (iot_data_list_t*) list;
  iot_element_t * element = iot_data_list_find_element (impl, cmp, arg);
  if (element) iot_data_list_remove_element (impl, element);
  return (element != NULL);
}

extern uint32_t iot_data_list_filter (iot_data_t * list, iot_data_cmp_fn cmp, const void * arg)
{
  uint32_t count = 0u;
  assert (list && cmp);
  iot_data_list_iter_t iter;
  iot_data_list_iter (list, &iter);
  while (iot_data_list_iter_next (&iter))
  {
    if (cmp (iot_data_list_iter_value (&iter), arg))
    {
      iot_data_list_iter_remove (&iter);
      count++;
    }
  }
  return count;
}

void iot_data_list_iter (const iot_data_t * list, iot_data_list_iter_t * iter)
{
  assert (iter && list && list->type == IOT_DATA_LIST);
  iter->_list = (const iot_data_list_t*) list;
  iter->_element = NULL;
}

bool iot_data_list_iter_next (iot_data_list_iter_t * iter)
{
  assert (iter);
  iter->_element = (iter->_element) ? iter->_element->next : iter->_list->tail;
  return (iter->_element != NULL);
}

bool iot_data_list_iter_has_next (const iot_data_list_iter_t * iter)
{
  assert (iter);
  return (iter->_element) ? (iter->_element->next != NULL) : (iter->_list->tail != NULL);
}

bool iot_data_list_iter_prev (iot_data_list_iter_t * iter)
{
  assert (iter);
  iter->_element = (iter->_element) ? iter->_element->prev : iter->_list->head;
  return (iter->_element != NULL);
}

const iot_data_t * iot_data_list_iter_value (const iot_data_list_iter_t * iter)
{
  assert (iter);
  return (iter->_element) ? iter->_element->value : NULL;
}

const char * iot_data_list_iter_string_value (const iot_data_list_iter_t * iter)
{
  assert (iter);
  return (iter->_element) ? iot_data_string (iter->_element->value) : NULL;
}

void * iot_data_list_iter_pointer_value (const iot_data_list_iter_t * iter)
{
  assert (iter);
  return (iter->_element) ? iot_data_pointer (iter->_element->value) : NULL;
}

iot_data_t * iot_data_list_iter_replace (const iot_data_list_iter_t * iter, iot_data_t * value)
{
  assert (iter && iter->_list && value && (iter->_list->base.element_type == IOT_DATA_MULTI || iter->_list->base.element_type == value->type));
  iot_data_t * res = (iter->_element) ? iter->_element->value : NULL;
  if (res)
  {
    iot_data_t * base = (iot_data_t*) &iter->_list->base;
    iot_data_hash_remove (base, res);
    iot_data_hash_add (base, value);
    iter->_element->value = value;
  }
  else
  {
    iot_data_free (value);
  }
  return res;
}

void iot_data_list_iter_push_after (const iot_data_list_iter_t * iter, iot_data_t * value)
{
  assert (iter && iter->_list && value && (iter->_list->base.element_type == IOT_DATA_MULTI || iter->_list->base.element_type == value->type));
  iot_data_t * base = (iot_data_t*) &iter->_list->base;
  if (iter->_element)
  {
    if (iter->_element == iter->_list->head)
    {
      iot_data_list_head_push (base, value);
    }
    else
    {
      iot_element_t * element = iot_element_alloc ();
      element->value = value;
      element->next = iter->_element->next;
      element->prev = iter->_element;
      element->next->prev = element;  // element->next is non-NULL because we aren't at the head
      iter->_element->next = element;
      iter->_list->head->length++;
      iot_data_hash_add (base, value);
    }
  }
  else
  {
    iot_data_list_tail_push (base, value);
  }
}

void iot_data_list_iter_push_before (const iot_data_list_iter_t * iter, iot_data_t * value)
{
  assert (iter && iter->_list && value && (iter->_list->base.element_type == IOT_DATA_MULTI || iter->_list->base.element_type == value->type));
  iot_data_t * base = (iot_data_t*) &iter->_list->base;
  if (iter->_element)
  {
    if (iter->_element == iter->_list->tail)
    {
      iot_data_list_tail_push (base, value);
    }
    else
    {
      iot_element_t * element = iot_element_alloc ();
      element->value = value;
      element->next = iter->_element;
      element->prev = iter->_element->prev;
      element->prev->next = element; // element->prev is non-NULL because we aren't at the tail
      iter->_element->prev = element;
      iter->_list->head->length++;
      iot_data_hash_add (base, value);
    }
  }
  else
  {
    iot_data_list_head_push (base, value);
  }
}

bool iot_data_list_iter_remove (iot_data_list_iter_t * iter)
{
  assert (iter && iter->_list);
  iot_data_list_t * impl = (iot_data_list_t*) iter->_list;
  iot_element_t * element = iter->_element;
  if (element)
  {
    iot_data_list_iter_prev (iter);
    iot_data_list_remove_element (impl, element);
  }
  return element != NULL;
}

#ifndef NDEBUG
// Check all elements of src are valid for the element type of dest
static bool iot_data_list_types_match (const iot_data_t * dest, const iot_data_t * src)
{
  if ((dest->element_type == IOT_DATA_MULTI) || (dest->element_type == src->element_type)) return true;
  iot_data_list_iter_t iter;
  iot_data_list_iter (src, &iter);
  while (iot_data_list_iter_next (&iter))
  {
    if (iot_data_list_iter_value (&iter)->type != dest->element_type) return false;
  }
  return true;
}
#endif

extern void iot_data_list_tail_push_list (iot_data_t * dest_list, iot_data_t * src_list, iot_data_ownership_t ownership)
{
  assert (dest_list && src_list && dest_list->type == IOT_DATA_LIST && src_list->type == IOT_DATA_LIST);
  if ((ownership == IOT_DATA_TAKE) && (dest_list == src_list)) ownership = IOT_DATA_REF; // Cannot take list into itself, so contents duplicated
  if (ownership == IOT_DATA_TAKE)
  {
    assert (iot_data_list_types_match (dest_list, src_list));
    iot_data_list_t * dest = (iot_data_list_t*) dest_list;
    iot_data_list_t * src = (iot_data_list_t*) src_list;
    if (src->tail)
    {
      dest_list->hash += iot_data_hash (src_list); // Sum of src element contributions. Calculates any pending src hash before lists are joined
      if (dest->tail)
      {
        dest->tail->prev = src->head;
        src->head->next = dest->tail;
        dest->tail = src->tail;
        dest->head->length += src->head->length;
      }
      else
      {
        dest->tail = src->tail;
        dest->head = src->head;
      }
      src->tail = NULL;
      src->head = NULL;
      src_list->hash = 0u;
    }
  }
  else
  {
    iot_data_list_iter_t iter;
    uint32_t count = iot_data_list_length (src_list); // Bounded, as src_list may be dest_list
    iot_data_list_iter (src_list, &iter);
    while (count-- && iot_data_list_iter_prev (&iter))
    {
      const iot_data_t * value = iot_data_list_iter_value (&iter);
      iot_data_list_tail_push (dest_list, ownership == IOT_DATA_REF ? iot_data_add_ref (value) : iot_data_copy (value));
    }
  }
}

extern void iot_data_list_head_push_list (iot_data_t * dest_list, iot_data_t * src_list, iot_data_ownership_t ownership)
{
  assert (dest_list && src_list && dest_list->type == IOT_DATA_LIST && src_list->type == IOT_DATA_LIST);
  if ((ownership == IOT_DATA_TAKE) && (dest_list == src_list)) ownership = IOT_DATA_REF; // Cannot take list into itself, so contents duplicated
  if (ownership == IOT_DATA_TAKE)
  {
    assert (iot_data_list_types_match (dest_list, src_list));
    iot_data_list_t * dest = (iot_data_list_t*) dest_list;
    iot_data_list_t * src = (iot_data_list_t*) src_list;
    if (src->head)
    {
      dest_list->hash += iot_data_hash (src_list); // Sum of src element contributions. Calculates any pending src hash before lists are joined
      if (dest->head)
      {
        dest->head->next = src->tail;
        src->tail->prev = dest->head;
        src->head->length += dest->head->length;
        dest->head = src->head;
      }
      else
      {
        dest->tail = src->tail;
        dest->head = src->head;
      }
      src->tail = NULL;
      src->head = NULL;
      src_list->hash = 0u;
    }
  }
  else
  {
    iot_data_list_iter_t iter;
    uint32_t count = iot_data_list_length (src_list); // Bounded, as src_list may be dest_list
    iot_data_list_iter (src_list, &iter);
    while (count-- && iot_data_list_iter_next (&iter))
    {
      const iot_data_t * value = iot_data_list_iter_value (&iter);
      iot_data_list_head_push (dest_list, ownership == IOT_DATA_REF ? iot_data_add_ref (value) : iot_data_copy (value));
    }
  }
}

void iot_data_list_tail_push (iot_data_t * list, iot_data_t * value)
{
  assert (list && value && (list->element_type == IOT_DATA_MULTI || list->element_type == value->type)); // Check element type matches for fixed type list
  iot_data_list_t * impl = (iot_data_list_t*) list;
  iot_element_t * element = impl->tail;
  impl->tail = iot_element_alloc ();
  impl->tail->value = value;
  impl->tail->next = element;
  if (element)
  {
    element->prev = impl->tail;
  }
  else
  {
    impl->head = impl->tail;
  }
  impl->head->length++;
  iot_data_hash_add (list, value);
}

iot_data_t * iot_data_list_tail_pop (iot_data_t * list)
{
  iot_data_t * value = NULL;
  assert (list);
  iot_data_list_t * impl = (iot_data_list_t*) list;
  iot_element_t * element = impl->tail;
  if (element)
  {
    value = element->value;
    impl->tail = element->next;
    if (impl->tail)
    {
      impl->tail->prev = NULL;
      impl->head->length--;
    }
    else
    {
      impl->head = NULL;
    }
    iot_data_hash_remove (list, value);
    iot_element_free (element);
  }
  return value;
}

void iot_data_list_head_push (iot_data_t * list, iot_data_t * value)
{
  assert (list && value && (list->element_type == IOT_DATA_MULTI || list->element_type == value->type)); // Check element type matches for fixed type list
  iot_data_list_t * impl = (iot_data_list_t*) list;
  iot_element_t * element = impl->head;
  impl->head = iot_element_alloc ();
  impl->head->value = value;
  impl->head->prev = element;
  if (element)
  {
    impl->head->length = element->length + 1;
    element->next = impl->head;
  }
  else
  {
    impl->tail = impl->head;
    impl->head->length = 1;
  }
  iot_data_hash_add (list, value);
}

iot_data_t * iot_data_list_head_pop (iot_data_t * list)
{
  assert (list);
  iot_data_t * value = NULL;
  iot_data_list_t * impl = (iot_data_list_t*) list;
  iot_element_t * element = impl->head;
  if (element)
  {
    value = element->value;
    impl->head = element->prev;
    if (impl->head)
    {
      impl->head->next = NULL;
      impl->head->length = element->length - 1;
    }
    else
    {
      impl->tail = NULL;
    }
    iot_data_hash_remove (list, value);
    iot_element_free (element);
  }
  return value;
}

iot_data_type_t iot_data_type (const iot_data_t * data)
{
  return data ? data->type : IOT_DATA_INVALID;
}

bool iot_data_is_of_type (const iot_data_t * data, iot_data_type_t type)
{
  return (data && (data->type == type));
}

bool iot_data_is_static (const iot_data_t * data)
{
  return (data && data->constant);
}

bool iot_data_contains_nan (const iot_data_t * data)
{
  const iot_data_type_t type = data ? data->type : IOT_DATA_INVALID;
  switch (type)
  {
  case IOT_DATA_FLOAT32:
    return isnan (iot_data_f32 (data));
  case IOT_DATA_FLOAT64:
    return isnan (iot_data_f64 (data));
  case IOT_DATA_ARRAY:
  {
    if (data->element_type == IOT_DATA_FLOAT32 || data->element_type == IOT_DATA_FLOAT64)
    {
      iot_data_array_iter_t iter;
      iot_data_array_iter (data, &iter);
      while (iot_data_array_iter_next (&iter))
      {
        const bool res = data->element_type == IOT_DATA_FLOAT32 ?
            isnan (*(float *) iot_data_array_iter_value (&iter)) :
            isnan (*(double *) iot_data_array_iter_value (&iter));
        if (res) return true;
      }
    }
    break;
  }
  case IOT_DATA_MAP:
  case IOT_DATA_VECTOR:
  case IOT_DATA_LIST:
  {
    iot_data_iter_t iter;
    iot_data_iter (data, &iter);
    while (iot_data_iter_next (&iter))
    {
      if (iot_data_contains_nan (iot_data_iter_value (&iter))) return true;
    }
    break;
  }
  default:
    break;
  }
  return false;
}

bool iot_data_is_nan (const iot_data_t * data)
{
  const iot_data_type_t type = data ? data->type : IOT_DATA_INVALID;
  if (type != IOT_DATA_FLOAT32 && type != IOT_DATA_FLOAT64) return false;
  return ((type == IOT_DATA_FLOAT32) ? isnan (iot_data_f32 (data)) : isnan (iot_data_f64 (data))) != 0;
}

bool iot_data_contains_infinity (const iot_data_t * data)
{
  const iot_data_type_t type = data ? data->type : IOT_DATA_INVALID;
  switch (type)
  {
  case IOT_DATA_FLOAT32:
    return isinf (iot_data_f32 (data));
  case IOT_DATA_FLOAT64:
    return isinf (iot_data_f64 (data));
  case IOT_DATA_ARRAY:
  {
    if (data->element_type == IOT_DATA_FLOAT32 || data->element_type == IOT_DATA_FLOAT64)
    {
      iot_data_array_iter_t iter;
      iot_data_array_iter (data, &iter);
      while (iot_data_array_iter_next (&iter))
      {
        const bool res = data->element_type == IOT_DATA_FLOAT32 ?
            isinf (*(float *) iot_data_array_iter_value (&iter)) :
            isinf (*(double *) iot_data_array_iter_value (&iter));
        if (res) return true;
      }
    }
    break;
  }
  case IOT_DATA_MAP:
  case IOT_DATA_VECTOR:
  case IOT_DATA_LIST:
  {
    iot_data_iter_t iter;
    iot_data_iter (data, &iter);
    while (iot_data_iter_next (&iter))
    {
      if (iot_data_contains_infinity (iot_data_iter_value (&iter))) return true;
    }
    break;
  }
  default:
    break;
  }
  return false;
}

bool iot_data_is_infinity (const iot_data_t * data)
{
  const iot_data_type_t type = data ? data->type : IOT_DATA_INVALID;
  if (type != IOT_DATA_FLOAT32 && type != IOT_DATA_FLOAT64) return false;
  return ((type == IOT_DATA_FLOAT32) ? isinf (iot_data_f32 (data)) : isinf (iot_data_f64 (data))) != 0;
}

static void iot_data_cache_add (iot_data_t * cache, iot_data_t ** data)
{
  iot_data_t * cached = (iot_data_t*) iot_data_map_get (cache, *data);
  if (cached)
  {
    iot_data_free (*data);
    iot_data_add_ref (cached);
    *data = cached;
  }
  else
  {
    iot_data_map_add (cache, iot_data_add_ref (*data), iot_data_add_ref (*data));
    if ((*data)->composed)
    {
      iot_data_compress_with_cache (*data, cache);
    }
  }
}

void iot_data_compress_with_cache (iot_data_t * data, iot_data_t * cache)
{
  assert (data && cache && (cache->key_type == IOT_DATA_MULTI) && (cache->element_type == IOT_DATA_MULTI));
  if (data->composed)
  {
    if (data->type == IOT_DATA_VECTOR)
    {
      iot_data_vector_iter_t iter;
      iot_data_vector_iter (data, &iter);
      while (iot_data_vector_iter_next (&iter))
      {
        if (iter._vector->values[iter._index]) iot_data_cache_add (cache, &(iter._vector->values[iter._index]));
      }
    }
    else if (data->type == IOT_DATA_LIST)
    {
      iot_data_list_iter_t iter;
      iot_data_list_iter (data, &iter);
      while (iot_data_list_iter_next (&iter))
      {
        iot_data_cache_add (cache, &(iter._element->value));
      }
    }
    else // Map
    {
      iot_data_map_iter_t iter;
      iot_data_map_iter (data, &iter);
      while (iot_data_map_iter_next (&iter))
      {
        iot_data_cache_add (cache, &(iter._node->value));
        iot_data_cache_add (cache, &(iter._node->key));
      }
    }
  }
}

void iot_data_compress (iot_data_t * data)
{
  iot_data_t * cache = iot_data_alloc_typed_map (IOT_DATA_MULTI, IOT_DATA_MULTI);
  iot_data_compress_with_cache (data, cache);
  iot_data_free (cache);
}

const void * iot_data_address (const iot_data_t * data)
{
  if (data)
  {
    if (data->type == IOT_DATA_POINTER) return ((const iot_data_pointer_t *) data)->value;
    else if (data->type < IOT_DATA_BINARY) return (const void *) &(((const iot_data_value_t *) data)->value);
    else if (data->type == IOT_DATA_BINARY || data->type == IOT_DATA_ARRAY) return ((const iot_data_array_t *) data)->data;
  }
  return NULL;
}

void iot_data_free (iot_data_t * data)
{
  if (data && !data->constant && ((atomic_fetch_sub (&data->refs, 1u) & IOT_DATA_REFS_MASK) <= 1u))
  {
    if (data->base.meta) iot_data_free (data->base.meta);
    switch (data->type)
    {
      case IOT_DATA_STRING:
      {
        iot_data_value_t * val = (iot_data_value_t*) data;
        if (data->release && (val->value.str != val->buff))
        {
          data->release_block ? iot_data_block_free (val->value.str) : free (val->value.str);
        }
        break;
      }
      case IOT_DATA_BINARY:
      case IOT_DATA_ARRAY:
      {
        if (data->release) free (((iot_data_array_t*) data)->data);
        break;
      }
      case IOT_DATA_MAP:
      {
        iot_node_free ((iot_data_map_t*) data, ((iot_data_map_t*) data)->tree);
        break;
      }
      case IOT_DATA_VECTOR:
      {
        iot_data_vector_t * vector = (iot_data_vector_t*) data;
        for (uint32_t i = 0; i < vector->size; i++)
        {
          iot_data_free (vector->values[i]);
        }
        free (vector->values);
        vector->size = 0;
        break;
      }
      case IOT_DATA_POINTER:
      {
        iot_data_pointer_t * pointer = (iot_data_pointer_t*) data;
        if (pointer->free_fn) (pointer->free_fn) (pointer->value);
        break;
      }
      case IOT_DATA_LIST:
      {
        iot_element_t * iter = ((iot_data_list_t*) data)->tail;
        while (iter)
        {
          iot_element_t * element = iter;
          iter = iter->next;
          iot_data_free (element->value);
          iot_element_free (element);
        }
        break;
      }
      default: break;
    }
    iot_data_block_free_data (data);
  }
}

// Parse a number, which must be in range for its type with nothing but white space following it
static bool iot_data_parse_number (iot_data_type_t type, const char * value, iot_data_union_t * un)
{
  static const int64_t min_vals[] = { INT8_MIN, 0, INT16_MIN, 0, INT32_MIN, 0, INT64_MIN, 0 };
  static const uint64_t max_vals[] = { INT8_MAX, UINT8_MAX, INT16_MAX, UINT16_MAX, INT32_MAX, UINT32_MAX, INT64_MAX, UINT64_MAX };
  char * end = NULL;
  errno = 0;
  switch (type)
  {
    case IOT_DATA_FLOAT32: un->f32 = strtof (value, &end); errno = 0; break; // Out of range values give infinity or zero
    case IOT_DATA_FLOAT64: un->f64 = strtod (value, &end); errno = 0; break;
    case IOT_DATA_INT8: case IOT_DATA_INT16: case IOT_DATA_INT32: case IOT_DATA_INT64:
    {
      long long val = strtoll (value, &end, 10);
      if (val < min_vals[type] || val > (long long) max_vals[type]) return false;
      switch (type)
      {
        case IOT_DATA_INT8: un->i8 = (int8_t) val; break;
        case IOT_DATA_INT16: un->i16 = (int16_t) val; break;
        case IOT_DATA_INT32: un->i32 = (int32_t) val; break;
        default: un->i64 = (int64_t) val; break;
      }
      break;
    }
    default: // Unsigned integer types
    {
      const char * ptr = value;
      while (isspace ((unsigned char) *ptr)) ptr++;
      if (*ptr == '-') return false; // strtoull accepts and negates negative values
      unsigned long long val = strtoull (value, &end, 10);
      if (val > max_vals[type]) return false;
      switch (type)
      {
        case IOT_DATA_UINT8: un->ui8 = (uint8_t) val; break;
        case IOT_DATA_UINT16: un->ui16 = (uint16_t) val; break;
        case IOT_DATA_UINT32: un->ui32 = (uint32_t) val; break;
        default: un->ui64 = (uint64_t) val; break;
      }
      break;
    }
  }
  if (errno || end == value) return false;
  while (isspace ((unsigned char) *end)) end++;
  return (*end == '\0');
}

iot_data_t * iot_data_alloc_from_string (iot_data_type_t type, const char * value)
{
  assert (value && ((type == IOT_DATA_STRING) || strlen (value)));

  if (type < IOT_DATA_BOOL)
  {
    iot_data_union_t un = { .ui64 = 0 }; // Largest member, so all zeroed
    if (iot_data_parse_number (type, value, &un))
    {
      switch (type)
      {
        case IOT_DATA_INT8: return iot_data_alloc_i8 (un.i8);
        case IOT_DATA_UINT8: return iot_data_alloc_ui8 (un.ui8);
        case IOT_DATA_INT16: return iot_data_alloc_i16 (un.i16);
        case IOT_DATA_UINT16: return iot_data_alloc_ui16 (un.ui16);
        case IOT_DATA_INT32: return iot_data_alloc_i32 (un.i32);
        case IOT_DATA_UINT32: return iot_data_alloc_ui32 (un.ui32);
        case IOT_DATA_INT64: return iot_data_alloc_i64 (un.i64);
        case IOT_DATA_UINT64: return iot_data_alloc_ui64 (un.ui64);
        case IOT_DATA_FLOAT32: return iot_data_alloc_f32 (un.f32);
        case IOT_DATA_FLOAT64: return iot_data_alloc_f64 (un.f64);
        default: assert (0);
      }
    }
  }
  if (type == IOT_DATA_BOOL)
  {
    if (strcasecmp (value, "t") == 0 || strcasecmp (value, "true") == 0 || strcmp (value, "1") == 0)
    {
      return iot_data_true;
    }
    else if (strcasecmp (value, "f") == 0 || strcasecmp (value, "false") == 0 || strcmp (value, "0") == 0)
    {
      return iot_data_false;
    }
    else
    {
      return NULL;
    }
  }
  if (type == IOT_DATA_STRING) return iot_data_alloc_string (value, IOT_DATA_COPY);
  return NULL;
}

static void iot_data_inc_dec (iot_data_t * data, bool inc)
{
  assert (data);
  iot_data_union_t * val = &((iot_data_value_t*) data)->value;
  switch (data->type) // Update value and hash (calculated as per value allocation)
  {
    case IOT_DATA_INT8: inc ? val->i8++ : val->i8--; data->hash = (uint32_t) val->i8; break;
    case IOT_DATA_UINT8: inc ? val->ui8++ : val->ui8--; data->hash = (uint32_t) val->ui8; break;
    case IOT_DATA_INT16: inc ? val->i16++ : val->i16--; data->hash = (uint32_t) val->i16; break;
    case IOT_DATA_UINT16: inc ? val->ui16++ : val->ui16--; data->hash = (uint32_t) val->ui16; break;
    case IOT_DATA_INT32: inc ? val->i32++ : val->i32--; data->hash = (uint32_t) val->i32; break;
    case IOT_DATA_UINT32: inc ? val->ui32++ : val->ui32--; data->hash = val->ui32; break;
    case IOT_DATA_INT64: inc ? val->i64++ : val->i64--; data->hash = (uint32_t) val->i64; break;
    case IOT_DATA_UINT64: inc ? val->ui64++ : val->ui64--; data->hash = (uint32_t) val->ui64; break;
    case IOT_DATA_FLOAT32: inc ? val->f32++ : val->f32--; data->hash = iot_data_hash_f32 (val->f32); break;
    case IOT_DATA_FLOAT64: inc ? val->f64++ : val->f64--; data->hash = iot_data_hash_f64 (val->f64); break;
    default: break;
  }
}

void iot_data_increment (iot_data_t * data)
{
  iot_data_inc_dec (data, true);
}

void iot_data_decrement (iot_data_t * data)
{
  iot_data_inc_dec (data, false);
}

iot_data_t * iot_data_alloc_from_strings (const char * type, const char * value)
{
  return iot_data_alloc_from_string (iot_data_name_type (type), value);
}

iot_data_t * iot_data_alloc_i8 (int8_t val)
{
  iot_data_value_t * data = iot_data_value_alloc (IOT_DATA_INT8, false);
  data->value.i8 = val;
  data->base.hash = (uint32_t) val;
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_ui8 (uint8_t val)
{
  iot_data_value_t * data = iot_data_value_alloc (IOT_DATA_UINT8, false);
  data->value.ui8 = val;
  data->base.hash = (uint32_t) val;
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_i16 (int16_t val)
{
  iot_data_value_t * data = iot_data_value_alloc (IOT_DATA_INT16, false);
  data->value.i16 = val;
  data->base.hash = (uint32_t) val;
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_ui16 (uint16_t val)
{
  iot_data_value_t * data = iot_data_value_alloc (IOT_DATA_UINT16, false);
  data->value.ui16 = val;
  data->base.hash = (uint32_t) val;
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_i32 (int32_t val)
{
  iot_data_value_t * data = iot_data_value_alloc (IOT_DATA_INT32, false);
  data->value.i32 = val;
  data->base.hash = (uint32_t) val;
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_ui32 (uint32_t val)
{
  iot_data_value_t * data = iot_data_value_alloc (IOT_DATA_UINT32, false);
  data->value.ui32 = val;
  data->base.hash = val;
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_i64 (int64_t val)
{
  iot_data_value_t * data = iot_data_value_alloc (IOT_DATA_INT64, false);
  data->value.i64 = val;
  data->base.hash = (uint32_t) val;
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_ui64 (uint64_t val)
{
  iot_data_value_t * data = iot_data_value_alloc (IOT_DATA_UINT64, false);
  data->value.ui64 = val;
  data->base.hash = (uint32_t) val;
  return (iot_data_t*) data;
}

static inline iot_data_value_base_t * iot_data_alloc_const_base (iot_data_static_t * data, iot_data_type_t type)
{
  assert (data);
  iot_data_value_base_t * bval = (iot_data_value_base_t*) data;
  memset (data, 0, sizeof (*data));
  iot_data_block_init (&bval->base, type);
  bval->base.constant = true;
  return bval;
}

iot_data_t * iot_data_alloc_const_ui64 (iot_data_static_t * data, uint64_t val)
{
  iot_data_value_base_t * bval = iot_data_alloc_const_base (data, IOT_DATA_UINT64);
  bval->value.ui64 = val;
  bval->base.hash = (uint32_t) val;
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_const_i64 (iot_data_static_t * data, int64_t val)
{
  iot_data_value_base_t * bval = iot_data_alloc_const_base (data, IOT_DATA_INT64);
  bval->value.i64 = val;
  bval->base.hash = (uint32_t) val;
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_const_ui32 (iot_data_static_t * data, uint32_t val)
{
  iot_data_value_base_t * bval = iot_data_alloc_const_base (data, IOT_DATA_UINT32);
  bval->value.ui32 = val;
  bval->base.hash = val;
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_const_i32 (iot_data_static_t * data, int32_t val)
{
  iot_data_value_base_t * bval = iot_data_alloc_const_base (data, IOT_DATA_INT32);
  bval->value.i32 = val;
  bval->base.hash = val;
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_const_ui16 (iot_data_static_t * data, uint16_t val)
{
  iot_data_value_base_t * bval = iot_data_alloc_const_base (data, IOT_DATA_UINT16);
  bval->value.ui16 = val;
  bval->base.hash = val;
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_const_i16 (iot_data_static_t * data, int16_t val)
{
  iot_data_value_base_t * bval = iot_data_alloc_const_base (data, IOT_DATA_INT16);
  bval->value.i16 = val;
  bval->base.hash = val;
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_const_ui8 (iot_data_static_t * data, uint8_t val)
{
  iot_data_value_base_t * bval = iot_data_alloc_const_base (data, IOT_DATA_UINT8);
  bval->value.ui8 = val;
  bval->base.hash = val;
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_const_i8 (iot_data_static_t * data, int8_t val)
{
  iot_data_value_base_t * bval = iot_data_alloc_const_base (data, IOT_DATA_INT8);
  bval->value.i8 = val;
  bval->base.hash = val;
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_const_f32 (iot_data_static_t * data, float val)
{
  iot_data_value_base_t * bval = iot_data_alloc_const_base (data, IOT_DATA_FLOAT32);
  bval->value.f32 = val;
  bval->base.hash = iot_data_hash_f32 (val);
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_const_f64 (iot_data_static_t * data, double val)
{
  iot_data_value_base_t * bval = iot_data_alloc_const_base (data, IOT_DATA_FLOAT64);
  bval->value.f64 = val;
  bval->base.hash = iot_data_hash_f64 (val);
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_f32 (float val)
{
  iot_data_value_t * data = iot_data_value_alloc (IOT_DATA_FLOAT32, false);
  data->value.f32 = val;
  data->base.hash = iot_data_hash_f32 (val);
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_f64 (double val)
{
  iot_data_value_t * data = iot_data_value_alloc (IOT_DATA_FLOAT64, false);
  data->value.f64 = val;
  data->base.hash = iot_data_hash_f64 (val);
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_bool (bool val)
{
  return val ? iot_data_true : iot_data_false; // Shared read only instances
}

iot_data_t * iot_data_alloc_null (void)
{
  return iot_data_null; // Shared read only instance
}

iot_data_t * iot_data_alloc_uuid_string (void)
{
  char *uuid_str = malloc (UUID_STR_LEN);
  iot_uuid_t uuid;
  iot_uuid_generate (uuid);
  iot_uuid_unparse (uuid, uuid_str);
  return iot_data_alloc_string (uuid_str, IOT_DATA_TAKE);
}

iot_data_t * iot_data_alloc_uuid (void)
{
  iot_uuid_t uuid;
  iot_uuid_generate (uuid);
  return iot_data_alloc_array (uuid, sizeof (iot_uuid_t), IOT_DATA_UINT8, IOT_DATA_COPY);
}

iot_data_t * iot_data_alloc_const_string (iot_data_static_t * data, const char * str)
{
  iot_data_value_base_t * val = (iot_data_value_base_t*) data;
  memset (data, 0, sizeof (*data));
  iot_data_block_init (&val->base, IOT_DATA_STRING);
  val->value.str = (char*) str;
  val->base.hash = iot_hash (str);
  val->base.constant = true;
  return (iot_data_t*) val;
}

iot_data_t * iot_data_alloc_const_pointer (iot_data_static_t * data, const void * ptr)
{
  iot_data_pointer_t * val = (iot_data_pointer_t*) data;
  memset (data, 0, sizeof (*data));
  iot_data_block_init (&val->base, IOT_DATA_POINTER);
  val->value = (void*) ptr;
  val->base.hash = (uint32_t) (intptr_t) ptr;
  val->base.constant = true;
  return (iot_data_t*) val;
}

iot_data_t * iot_data_alloc_string (const char * val, iot_data_ownership_t ownership)
{
  assert (val);
  iot_data_value_t * data = iot_data_value_alloc (IOT_DATA_STRING, ownership);
  data->value.str = (char*) val;
  if (ownership == IOT_DATA_COPY)
  {
    size_t len = strlen (val);
    data->base.hash = iot_hash_data ((const uint8_t*) val, len); // Same as iot_hash, using known length
    if (len < IOT_DATA_VALUE_BUFF_SIZE) // If string small enough save in iot_data_value_t buffer
    {
      data->value.str = data->buff;
    }
    else if (len < IOT_DATA_BLOCK_SIZE) // If less than size of block save in block
    {
      data->value.str = iot_data_alloc_block ();
      data->base.release_block = true;
    }
    else // Allocate as last resort
    {
      data->value.str = malloc (len + 1u);
    }
    memcpy (data->value.str, val, len + 1u);
  }
  else
  {
    data->base.hash = iot_hash (val);
  }
  return (iot_data_t*) data;
}

iot_data_t * iot_data_alloc_string_fmt (const char *format, ...)
{
  char buff[128];
  va_list args;

  // Format into local buffer, only formatting again if result too long for buffer
  va_start (args, format);
  const int len = vsnprintf (buff, sizeof (buff), format, args);
  va_end (args);
  if (len < 0) return iot_data_alloc_string ("", IOT_DATA_REF); // Formatting error
  const size_t n = 1u + (size_t) len;
  if (n <= sizeof (buff)) return iot_data_alloc_string (buff, IOT_DATA_COPY); // Short strings held in data block

  char * str = malloc (n);
  va_start (args, format);
  vsnprintf (str, n, format, args);
  va_end (args);
  return iot_data_alloc_string (str, IOT_DATA_TAKE);
}

extern iot_data_t * iot_data_alloc_binary (void * data, uint32_t length, iot_data_ownership_t ownership)
{
  iot_data_t * bin = iot_data_alloc_array (data, length, IOT_DATA_UINT8, ownership);
  bin->type = IOT_DATA_BINARY;
  bin->element_type = IOT_DATA_UINT8;
  return bin;
}

extern void * iot_data_binary_take (iot_data_t * data, uint32_t * len)
{
  void * ret;
  assert (data && len && (data->type == IOT_DATA_BINARY || data->type == IOT_DATA_ARRAY));
  iot_data_array_t * array = (iot_data_array_t*) data;
  *len = iot_data_array_size (data);
  if (array->base.release && ((atomic_load (&data->refs) & IOT_DATA_REFS_MASK) == 1u))
  {
    ret = array->data;
    array->data = NULL;
    array->length = 0u;
    array->base.hash = 0u; // Hash of empty array
    iot_data_set_rehash (&array->base, false);
  }
  else
  {
    ret = malloc (*len);
    memcpy (ret, array->data, *len);
  }
  return ret;
}


extern void iot_data_array_to_binary (iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_ARRAY || data->type == IOT_DATA_BINARY) && data->element_type == IOT_DATA_UINT8);
  data->type = IOT_DATA_BINARY;
}

extern void iot_data_binary_to_array (iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_ARRAY || data->type == IOT_DATA_BINARY) && data->element_type == IOT_DATA_UINT8);
  data->type = IOT_DATA_ARRAY;
}

extern iot_data_t * iot_data_binary_from_string (const iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_STRING));
  const char * ptr = iot_data_string (data);
  return iot_data_alloc_binary ((void*) ptr, strlen (ptr), IOT_DATA_COPY);
}

extern iot_data_t * iot_data_string_from_binary (const iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_BINARY));
  uint32_t len = iot_data_array_length (data);
  char * str = malloc (len + 1u);
  memcpy (str, iot_data_address (data), len);
  str[len] = '\0';
  return iot_data_alloc_string (str, IOT_DATA_TAKE);
}

extern iot_data_t * iot_data_alloc_array (void * data, uint32_t length, iot_data_type_t type, iot_data_ownership_t ownership)
{
  assert ((type <= IOT_DATA_BOOL) && ((length > 0 && data != NULL) || length == 0));
  iot_data_array_t * array = iot_data_block_alloc_data (IOT_DATA_ARRAY);
  size_t size = iot_data_type_sizes[type] * length;
  if (length == 0) // Empty array has no data
  {
    if (data && (ownership == IOT_DATA_TAKE)) free (data);
    data = NULL;
  }
  array->base.element_type = type;
  array->data = data;
  array->length = length;

  //defer hashing
  array->base.hash = 0;
  iot_data_set_rehash (&array->base, true);

  array->base.release = array->data ? (ownership != IOT_DATA_REF) : false;
  if (data && (ownership == IOT_DATA_COPY))
  {
    array->data = malloc (size);
    memcpy (array->data, data, size);
  }
  return (iot_data_t*) array;
}

extern iot_data_type_t iot_data_array_type (const iot_data_t * array)
{
  assert (array && (array->type == IOT_DATA_ARRAY || array->type == IOT_DATA_BINARY));
  return array->element_type;
}

extern bool iot_data_array_is_of_type (const iot_data_t * array, iot_data_type_t type)
{
  return (array && (array->type == IOT_DATA_ARRAY || array->type == IOT_DATA_BINARY) && (array->element_type == type));
}

extern uint32_t iot_data_array_size (const iot_data_t * array)
{
  assert (array && (array->type == IOT_DATA_ARRAY || array->type == IOT_DATA_BINARY));
  const iot_data_array_t * arr = (const iot_data_array_t *) array;
  return (arr->length * iot_data_type_sizes[arr->base.element_type]);
}

extern uint32_t iot_data_array_length (const iot_data_t * array)
{
  assert (array && (array->type == IOT_DATA_ARRAY || array->type == IOT_DATA_BINARY));
  return ((const iot_data_array_t*) array)->length;
}

iot_data_t * iot_data_alloc_array_from_base64 (const char * value)
{
  iot_data_t * result = NULL;
  assert (value);
  size_t  len = iot_b64_maxdecodesize (value);
  uint8_t * data = malloc (len);

  if (iot_b64_decode (value, data, &len))
  {
    result = iot_data_alloc_array (data, (uint32_t) len, IOT_DATA_UINT8, IOT_DATA_TAKE);
  }
  else
  {
    free (data);
  }
  return result;
}

void * iot_data_array_get (const iot_data_t * array, uint32_t index)
{
  const iot_data_array_t * arr = (const iot_data_array_t*) array;
  assert (array && (array->type == IOT_DATA_ARRAY));
  assert (index < arr->length);
  return (uint8_t*) (arr->data) + (index * iot_data_type_sizes[arr->base.element_type]);
}

int8_t iot_data_i8 (const iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_INT8));
  return ((const iot_data_value_t*) data)->value.i8;
}

uint8_t iot_data_ui8 (const iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_UINT8));
  return ((const iot_data_value_t*) data)->value.ui8;
}

int16_t iot_data_i16 (const iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_INT16));
  return ((const iot_data_value_t*) data)->value.i16;
}

uint16_t iot_data_ui16 (const iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_UINT16));
  return ((const iot_data_value_t*) data)->value.ui16;
}

int32_t iot_data_i32 (const iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_INT32));
  return ((const iot_data_value_t*) data)->value.i32;
}

uint32_t iot_data_ui32 (const iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_UINT32));
  return ((const iot_data_value_t*) data)->value.ui32;
}

int64_t iot_data_i64 (const iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_INT64));
  return ((const iot_data_value_t*) data)->value.i64;
}

uint64_t iot_data_ui64 (const iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_UINT64));
  return ((const iot_data_value_t*) data)->value.ui64;
}

float iot_data_f32 (const iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_FLOAT32));
  return ((const iot_data_value_t*) data)->value.f32;
}

double iot_data_f64 (const iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_FLOAT64));
  return ((const iot_data_value_t*) data)->value.f64;
}

bool iot_data_bool (const iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_BOOL));
  return ((const iot_data_value_t*) data)->value.bl;
}

const char * iot_data_string (const iot_data_t * data)
{
  assert (data);
  return (data->type == IOT_DATA_STRING) ? ((const iot_data_value_t*) data)->value.str : NULL;
}

void * iot_data_pointer (const iot_data_t * data)
{
  assert (data);
  return (data->type == IOT_DATA_POINTER) ? ((iot_data_pointer_t*) data)->value : NULL;
}

bool iot_data_map_remove (iot_data_t * map, const iot_data_t * key)
{
  iot_data_t * ret = iot_data_map_take (map, key);
  iot_data_free (ret);
  return ret != NULL;
}

void iot_data_string_map_add (iot_data_t * map, const char * key, iot_data_t * val)
{
  assert (key);
  iot_data_map_add (map, iot_data_alloc_string (key, IOT_DATA_REF), val);
}

bool iot_data_string_map_remove (iot_data_t * map, const char * key)
{
  bool ret = false;
  if (key)
  {
    iot_data_static_t skey;
    iot_data_alloc_const_string (&skey, key);
    ret = iot_data_map_remove (map, IOT_DATA_STATIC (&skey));
  }
  return ret;
}

void iot_data_map_add (iot_data_t * map, iot_data_t * key, iot_data_t * val)
{
  assert (map && key && val);
  assert (map->type == IOT_DATA_MAP);
  assert (key->type == map->key_type || map->key_type == IOT_DATA_MULTI);
  assert (map->element_type == val->type || map->element_type == IOT_DATA_MULTI);
  iot_node_add ((iot_data_map_t*) map, key, val, true);
}

bool iot_data_map_add_unused (iot_data_t * map, iot_data_t * key, iot_data_t * val)
{
  assert (map && key && val);
  assert (map->type == IOT_DATA_MAP);
  assert (key->type == map->key_type || map->key_type == IOT_DATA_MULTI);
  assert (map->element_type == val->type || map->element_type == IOT_DATA_MULTI);
  bool add = iot_node_add ((iot_data_map_t *) map, key, val, false);
  if (! add)
  {
    iot_data_free (key);
    iot_data_free (val);
  }
  return add;
}

void iot_data_map_merge (iot_data_t * map, const iot_data_t * add)
{
  assert (map && (map->type == IOT_DATA_MAP));
  if (add)
  {
    assert (add->type == IOT_DATA_MAP);
    assert (map->key_type == IOT_DATA_MULTI || (map->key_type == add->key_type));
    iot_data_map_iter_t iter;
    iot_data_map_iter (add, &iter);
    while (iot_data_map_iter_next (&iter))
    {
      iot_data_map_add (map, iot_data_add_ref (iot_data_map_iter_key (&iter)), iot_data_add_ref (iot_data_map_iter_value (&iter)));
    }
  }
}

uint32_t iot_data_map_size (const iot_data_t * map)
{
  assert (map && (map->type == IOT_DATA_MAP));
  return ((const iot_data_map_t*) map)->size;
}

bool iot_data_map_base64_to_array (const iot_data_t * map, const iot_data_t * key)
{
  assert (map && (map->type == IOT_DATA_MAP));
  assert (key && ((map->key_type == IOT_DATA_MULTI) || (key->type == map->key_type)));

  iot_data_t * array = NULL;
  const iot_data_map_t * mp = (const iot_data_map_t*) map;
  iot_node_t * node = iot_node_find (mp->tree, key);

  // Value can only be replaced by an array if map element type allows it
  if (node && (node->value->type == IOT_DATA_STRING) && (map->element_type == IOT_DATA_MULTI))
  {
    array = iot_data_alloc_array_from_base64 (((iot_data_value_t*) node->value)->value.str);
    if (array)
    {
      iot_data_free (node->value);
      node->value = array;
    }
  }
  return (array != NULL);
}

const iot_data_t * iot_data_map_get (const iot_data_t * map, const iot_data_t * key)
{
  assert (map && key && (map->type == IOT_DATA_MAP));
  const iot_node_t * node = iot_node_find (((const iot_data_map_t*) map)->tree, key);
  return node ? node->value : NULL;
}

iot_data_t * iot_data_map_take (iot_data_t * map, const iot_data_t * key)
{
  iot_data_t * ret = NULL;
  assert (map && (map->type == IOT_DATA_MAP));
  if (key)
  {
    iot_data_map_t * mp = (iot_data_map_t*) map;
    uint32_t contribution = iot_data_hash_element (key); // Before removal, as key may be the map key freed on removal
    if ((ret = iot_node_remove (mp, key)))
    {
      mp->base.hash -= contribution; // Equal keys have equal hashes
      mp->size--;
    }
  }
  return ret;
}

iot_data_t * iot_data_string_map_take (iot_data_t * map, const char * key)
{
  assert (map && key);
  iot_data_static_t skey;
  iot_data_alloc_const_string (&skey, key);
  return iot_data_map_take (map, IOT_DATA_STATIC (&skey));
}

const iot_data_t * iot_data_map_get_typed (const iot_data_t * map, const iot_data_t * key, iot_data_type_t type)
{
  assert (map && key && (map->type == IOT_DATA_MAP));
  const iot_node_t * node = iot_node_find (((const iot_data_map_t*) map)->tree, key);
  return (node && (node->value->type == type)) ? node->value : NULL;
}

const iot_data_t * iot_data_string_map_get (const iot_data_t * map, const char * key)
{
  assert (map && key);
  iot_data_static_t skey;
  iot_data_alloc_const_string (&skey, key);
  return iot_data_map_get (map, IOT_DATA_STATIC (&skey));
}

const char * iot_data_map_get_string (const iot_data_t * map, const iot_data_t * key)
{
  const iot_data_t * data = iot_data_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_STRING) ? iot_data_string (data) : NULL;
}

bool iot_data_map_get_number (const iot_data_t * map, const iot_data_t * key, iot_data_type_t type, void * val)
{
  const iot_data_t * data = iot_data_map_get (map, key);
  return data ? iot_data_cast (data, type, val) : false;
}

extern bool iot_data_map_get_int (const iot_data_t * map, const iot_data_t * key, int * val)
{
  const iot_data_t * data = iot_data_map_get (map, key);
  return data ? iot_data_cast (data, (sizeof (int) == sizeof (int32_t)) ? IOT_DATA_INT32 : IOT_DATA_INT64, val) : false;
}

int64_t iot_data_map_get_i64 (const iot_data_t * map, const iot_data_t * key, int64_t default_val)
{
  const iot_data_t * data = iot_data_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_INT64) ? iot_data_i64 (data) : default_val;
}

uint64_t iot_data_map_get_ui64 (const iot_data_t * map, const iot_data_t * key, uint64_t default_val)
{
  const iot_data_t * data = iot_data_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_UINT64) ? iot_data_ui64 (data) : default_val;
}

int32_t iot_data_map_get_i32 (const iot_data_t * map, const iot_data_t * key, int32_t default_val)
{
  const iot_data_t * data = iot_data_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_INT32) ? iot_data_i32 (data) : default_val;
}

uint32_t iot_data_map_get_ui32 (const iot_data_t * map, const iot_data_t * key, uint32_t default_val)
{
  const iot_data_t * data = iot_data_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_UINT32) ? iot_data_ui32 (data) : default_val;
}

bool iot_data_map_get_bool (const iot_data_t * map, const iot_data_t * key, bool default_val)
{
  const iot_data_t * data = iot_data_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_BOOL) ? iot_data_bool (data) : default_val;
}

double iot_data_map_get_f64 (const iot_data_t * map, const iot_data_t * key, double default_val)
{
  const iot_data_t * data = iot_data_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_FLOAT64) ? iot_data_f64 (data) : default_val;
}

void * iot_data_map_get_pointer (const iot_data_t * map, const iot_data_t * key)
{
  const iot_data_t * data = iot_data_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_POINTER) ? iot_data_pointer (data) : NULL;
}

const iot_data_t * iot_data_map_get_vector (const iot_data_t * map, const iot_data_t * key)
{
  const iot_data_t * data = iot_data_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_VECTOR) ? data : NULL;
}

const iot_data_t * iot_data_map_get_map (const iot_data_t * map, const iot_data_t * key)
{
  const iot_data_t * data = iot_data_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_MAP) ? data : NULL;
}

const iot_data_t * iot_data_map_get_array (const iot_data_t * map, const iot_data_t * key)
{
  const iot_data_t * data = iot_data_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_ARRAY) ? data : NULL;
}

const iot_data_t * iot_data_map_get_list (const iot_data_t * map, const iot_data_t * key)
{
  const iot_data_t * data = iot_data_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_LIST) ? data : NULL;
}

const char * iot_data_string_map_get_string (const iot_data_t * map, const char * key)
{
  const iot_data_t * data = iot_data_string_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_STRING) ? iot_data_string (data) : NULL;
}

bool iot_data_string_map_get_number (const iot_data_t * map, const char * key, iot_data_type_t type, void * val)
{
  const iot_data_t * data = iot_data_string_map_get (map, key);
  return data ? iot_data_cast (data, type, val) : false;
}

extern bool iot_data_string_map_get_int (const iot_data_t * map, const char * key, int * val)
{
  const iot_data_t * data = iot_data_string_map_get (map, key);
  return data ? iot_data_cast (data, (sizeof (int) == sizeof (int32_t)) ? IOT_DATA_INT32 : IOT_DATA_INT64, val) : false;
}

int64_t iot_data_string_map_get_i64 (const iot_data_t * map, const char * key, int64_t default_val)
{
  const iot_data_t * data = iot_data_string_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_INT64) ? iot_data_i64 (data) : default_val;
}

uint64_t iot_data_string_map_get_ui64 (const iot_data_t * map, const char * key, uint64_t default_val)
{
  const iot_data_t * data = iot_data_string_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_UINT64) ? iot_data_ui64 (data) : default_val;
}

int32_t iot_data_string_map_get_i32 (const iot_data_t * map, const char * key, int32_t default_val)
{
  const iot_data_t * data = iot_data_string_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_INT32) ? iot_data_i32 (data) : default_val;
}

uint32_t iot_data_string_map_get_ui32 (const iot_data_t * map, const char * key, uint32_t default_val)
{
  const iot_data_t * data = iot_data_string_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_UINT32) ? iot_data_ui32 (data) : default_val;
}

bool iot_data_string_map_get_bool (const iot_data_t * map, const char * key, bool default_val)
{
  const iot_data_t * data = iot_data_string_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_BOOL) ? iot_data_bool (data) : default_val;
}

double iot_data_string_map_get_f64 (const iot_data_t * map, const char * key, double default_val)
{
  const iot_data_t * data = iot_data_string_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_FLOAT64) ? iot_data_f64 (data) : default_val;
}

void * iot_data_string_map_get_pointer (const iot_data_t * map, const char * key)
{
  const iot_data_t * data = iot_data_string_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_POINTER) ? iot_data_pointer (data) : NULL;
}

const iot_data_t * iot_data_string_map_get_vector (const iot_data_t * map, const char * key)
{
  const iot_data_t * data = iot_data_string_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_VECTOR) ? data : NULL;
}

const iot_data_t * iot_data_string_map_get_map (const iot_data_t * map, const char * key)
{
  const iot_data_t * data = iot_data_string_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_MAP) ? data : NULL;
}

const iot_data_t * iot_data_string_map_get_list (const iot_data_t * map, const char * key)
{
  const iot_data_t * data = iot_data_string_map_get (map, key);
  return (iot_data_type (data) == IOT_DATA_LIST) ? data : NULL;
}

iot_data_type_t iot_data_map_key_type (const iot_data_t * map)
{
  assert (map && (map->type == IOT_DATA_MAP));
  return map->key_type;
}

extern bool iot_data_map_key_is_of_type (const iot_data_t * map, iot_data_type_t type)
{
  return (map && (map->type == IOT_DATA_MAP) && (map->key_type == type));
}

void iot_data_vector_add (iot_data_t * vector, uint32_t index, iot_data_t * val)
{
  iot_data_vector_t * arr = (iot_data_vector_t*) vector;
  assert (vector && (vector->type == IOT_DATA_VECTOR));
  assert (index < arr->size);
  assert ((val == NULL) || (val && (vector->element_type == IOT_DATA_MULTI || vector->element_type == val->type))); // Check element type matches for fixed type vector
  iot_data_t * element = arr->values[index];
  iot_data_hash_remove (vector, element);
  iot_data_hash_add (vector, val);
  iot_data_free (element);
  arr->values[index] = val;
}

const iot_data_t * iot_data_vector_get (const iot_data_t * vector, uint32_t index)
{
  const iot_data_vector_t * arr = (const iot_data_vector_t*) vector;
  assert (vector && (vector->type == IOT_DATA_VECTOR));
  assert (index < arr->size);
  return arr->values[index];
}

void * iot_data_vector_get_pointer (const iot_data_t * vector, uint32_t index)
{
  const iot_data_vector_t * arr = (iot_data_vector_t*) vector;
  assert (vector && (vector->type == IOT_DATA_VECTOR));
  iot_data_t * data = (index < arr->size) ? arr->values[index] : NULL;
  return (data && (data->type == IOT_DATA_POINTER)) ? ((iot_data_pointer_t*) data)->value : NULL;
}

void iot_data_vector_resize (iot_data_t * vector, uint32_t size)
{
  iot_data_vector_t * vec = (iot_data_vector_t*) vector;
  assert (vector && (vector->type == IOT_DATA_VECTOR));
  if (size < vec->size)
  {
    for (uint32_t i = size; i < vec->size; i++)
    {
      iot_data_hash_remove (vector, vec->values[i]);
      iot_data_free (vec->values[i]);
    }
  }
  else if (size > vec->size)
  {
    vec->values = realloc (vec->values, size * sizeof (iot_data_t*));
    memset (&vec->values[vec->size], 0, (size - vec->size) * sizeof (iot_data_t*));
  }
  vec->size = size; // Added slots are empty so do not change hash
}

uint32_t iot_data_vector_compact (iot_data_t * vector)
{
  iot_data_vector_t * vec = (iot_data_vector_t*) vector;
  assert (vector && (vector->type == IOT_DATA_VECTOR));
  uint32_t new_size = 0u;
  for (uint32_t i = 0; i < vec->size; i++) // Single pass, moving each element down over preceding empty slots
  {
    if (vec->values[i])
    {
      if (i != new_size)
      {
        vec->values[new_size] = vec->values[i];
        vec->values[i] = NULL;
      }
      new_size++;
    }
  }
  vec->size = new_size; // Empty slots do not contribute to hash, so unchanged
  return new_size;
}

uint32_t iot_data_vector_size (const iot_data_t * vector)
{
  assert (vector && (vector->type == IOT_DATA_VECTOR));
  return ((const iot_data_vector_t*) vector)->size;
}

// Depth of vector nesting. A vector is only regarded as multi-dimensional if all its elements are vectors (or arrays,
// as last dimension slices) of the same depth. Stops at the first element that is neither, so does not walk vectors of values.

static uint32_t iot_data_vector_depth (const iot_data_vector_t * vector)
{
  uint32_t depth = 0u;
  for (uint32_t i = 0; i < vector->size; i++)
  {
    const iot_data_t * element = vector->values[i];
    uint32_t dp = 0u;
    if (element && (element->type == IOT_DATA_VECTOR)) dp = iot_data_vector_depth ((const iot_data_vector_t*) element);
    else if (element && (element->type == IOT_DATA_ARRAY)) dp = 1u;
    if (i == 0u) depth = dp;
    if ((dp == 0u) || (dp != depth))
    {
      depth = 0u;
      break;
    }
  }
  return depth + 1u;
}

// Check vector sizes at each level are the same, recording them in dims (UINT32_MAX if not yet set). Within depth,
// all elements are known to be vectors, or arrays at the last level.

static bool iot_data_vector_dims (const iot_data_t * slice, uint32_t * dims, uint32_t depth)
{
  bool is_vector = (slice->type == IOT_DATA_VECTOR);
  uint32_t size = is_vector ? ((const iot_data_vector_t*) slice)->size : ((const iot_data_array_t*) slice)->length;
  if (*dims == UINT32_MAX) *dims = size;
  bool ok = (*dims == size);
  for (uint32_t i = 0; ok && is_vector && (depth > 1u) && (i < size); i++)
  {
    ok = iot_data_vector_dims (((const iot_data_vector_t*) slice)->values[i], dims + 1, depth - 1u);
  }
  return ok;
}

// Dimension at index, copied as a caller's IOT_DATA_REF array may not be aligned for uint32_t

static inline uint32_t iot_data_dim (const void * dims, uint32_t index)
{
  uint32_t dim;
  memcpy (&dim, (const uint8_t*) dims + index * sizeof (uint32_t), sizeof (uint32_t));
  return dim;
}

// Product of dimensions, false if it exceeds UINT32_MAX

static bool iot_data_dims_product (const void * dims, uint32_t ndims, uint32_t * total)
{
  uint64_t product = 1u;
  for (uint32_t i = 0; (i < ndims) && (product <= UINT32_MAX); i++) product *= iot_data_dim (dims, i);
  *total = (product <= UINT32_MAX) ? (uint32_t) product : 0u;
  return (product <= UINT32_MAX);
}

iot_data_t * iot_data_vector_dimensions (const iot_data_t * vector, uint32_t * total)
{
  assert (total && vector && (vector->type == IOT_DATA_VECTOR));
  iot_data_t * dimarray = NULL;
  uint32_t depth = iot_data_vector_depth ((const iot_data_vector_t*) vector);
  uint32_t * dims = malloc (depth * sizeof (uint32_t));
  memset (dims, 0xff, depth * sizeof (uint32_t)); // All UINT32_MAX (not yet set)
  *total = 0u;
  if (iot_data_vector_dims (vector, dims, depth) && iot_data_dims_product (dims, depth, total))
  {
    dimarray = iot_data_alloc_array (dims, depth, IOT_DATA_UINT32, IOT_DATA_TAKE);
  }
  else
  {
    free (dims);
  }
  return dimarray;
}

iot_data_t * iot_data_to_dimensions (const iot_data_t * dims, uint32_t * total)
{
  assert (total);
  iot_data_t * result = NULL;
  uint32_t ndims = 0u;
  *total = 0u;
  if (dims && (dims->type == IOT_DATA_VECTOR)) ndims = ((const iot_data_vector_t*) dims)->size;
  else if (dims && (dims->type == IOT_DATA_ARRAY) && (dims->element_type < IOT_DATA_FLOAT32)) ndims = ((const iot_data_array_t*) dims)->length;
  if (ndims)
  {
    uint32_t * values = malloc (ndims * sizeof (uint32_t));
    bool valid = true;
    for (uint32_t i = 0; valid && (i < ndims); i++)
    {
      iot_data_union_t dim = { .ui64 = 0 };
      iot_data_type_t type;
      if (dims->type == IOT_DATA_VECTOR)
      {
        const iot_data_t * element = ((const iot_data_vector_t*) dims)->values[i];
        type = element ? element->type : IOT_DATA_NULL;
        if (type < IOT_DATA_FLOAT32) dim = ((const iot_data_value_t*) element)->value;
      }
      else
      {
        type = dims->element_type;
        memcpy (&dim, (const uint8_t*) ((const iot_data_array_t*) dims)->data + i * iot_data_type_sizes[type], iot_data_type_sizes[type]);
      }
      // Integer types only, so dimensions such as 3.5 are rejected rather than truncated
      valid = (type < IOT_DATA_FLOAT32) && iot_data_cast_val (dim, &values[i], type, IOT_DATA_UINT32) && (values[i] > 0u);
    }
    if (valid && iot_data_dims_product (values, ndims, total))
    {
      result = iot_data_alloc_array (values, ndims, IOT_DATA_UINT32, IOT_DATA_TAKE);
    }
    else
    {
      free (values);
    }
  }
  return result;
}

uint32_t iot_data_dimensions_total (const iot_data_t * dims)
{
  uint32_t total = 0u;
  if (dims && (dims->type == IOT_DATA_ARRAY) && (dims->element_type == IOT_DATA_UINT32))
  {
    const iot_data_array_t * array = (const iot_data_array_t*) dims;
    if (array->length) iot_data_dims_product (array->data, array->length, &total);
  }
  return total;
}

typedef struct iot_data_flatten_t
{
  const void * dims;     // Dimensions, read with iot_data_dim
  uint32_t ndims;
  iot_data_type_t etype; // Element type
  uint8_t * buff;        // Element buffer for an array result
  iot_data_t * vector;   // Element vector for a vector result
  uint32_t esize;        // Element size for an array result
  uint32_t index;        // Next element index
} iot_data_flatten_t;

static bool iot_data_flatten_element (iot_data_flatten_t * ctx, const iot_data_t * element)
{
  bool ok = (element != NULL);
  if (ok && ctx->vector)
  {
    bool slice = (element->type == IOT_DATA_VECTOR) || (element->type == IOT_DATA_ARRAY);
    ok = (ctx->etype == IOT_DATA_MULTI) ? !slice : (element->type == ctx->etype);
    if (ok) iot_data_vector_add (ctx->vector, ctx->index, iot_data_add_ref (element));
  }
  else if (ok)
  {
    ok = (element->type <= IOT_DATA_BOOL) && iot_data_cast (element, ctx->etype, ctx->buff + ctx->index * ctx->esize);
  }
  ctx->index++;
  return ok;
}

static bool iot_data_flatten_array (iot_data_flatten_t * ctx, const iot_data_array_t * array)
{
  bool ok = (array->length == 0u) || (iot_data_array_cast_to (array, ctx->etype, ctx->buff + ctx->index * ctx->esize, true) == array->length);
  ctx->index += array->length;
  return ok;
}

// Flatten one level of a nested vector in row-major order, checking it against the dimensions

static bool iot_data_flatten_level (iot_data_flatten_t * ctx, const iot_data_t * slice, uint32_t level)
{
  bool last = (level + 1u == ctx->ndims);
  bool ok = false;
  if (slice && (slice->type == IOT_DATA_ARRAY))
  {
    const iot_data_array_t * array = (const iot_data_array_t*) slice;
    ok = last && !ctx->vector && (array->length == iot_data_dim (ctx->dims, level)) && iot_data_flatten_array (ctx, array);
  }
  else if (slice && (slice->type == IOT_DATA_VECTOR))
  {
    const iot_data_vector_t * vector = (const iot_data_vector_t*) slice;
    ok = (vector->size == iot_data_dim (ctx->dims, level));
    for (uint32_t i = 0; ok && (i < vector->size); i++)
    {
      ok = last ? iot_data_flatten_element (ctx, vector->values[i]) : iot_data_flatten_level (ctx, vector->values[i], level + 1u);
    }
  }
  return ok;
}

iot_data_t * iot_data_vector_flatten (const iot_data_t * vector, const iot_data_t * dims, const iot_typecode_t * type)
{
  assert (vector && (vector->type == IOT_DATA_VECTOR) && type);
  assert (((type->type == IOT_DATA_ARRAY) && (type->element_type <= IOT_DATA_BOOL)) || (type->type == IOT_DATA_VECTOR));
  iot_data_t * result = NULL;
  uint32_t total = 0u;
  iot_data_t * found = dims ? NULL : iot_data_vector_dimensions (vector, &total);
  if (dims) total = iot_data_dimensions_total (dims);
  else dims = found;
  if (dims && ((total > 0u) || (dims == found))) // Given dimensions must be valid (so a UINT32 array), found dimensions may contain zero
  {
    const iot_data_array_t * dimarray = (const iot_data_array_t*) dims;
    iot_data_flatten_t ctx = { .dims = dimarray->data, .ndims = dimarray->length, .etype = type->element_type };
    if (type->type == IOT_DATA_ARRAY)
    {
      ctx.esize = iot_data_type_sizes[ctx.etype];
      ctx.buff = total ? calloc (total, ctx.esize) : NULL; // Empty arrays have NULL data
    }
    else
    {
      ctx.vector = iot_data_alloc_typed_vector (total, ctx.etype);
    }
    if (iot_data_flatten_level (&ctx, vector, 0u))
    {
      result = ctx.vector ? ctx.vector : iot_data_alloc_array (ctx.buff, total, ctx.etype, IOT_DATA_TAKE);
    }
    else
    {
      free (ctx.buff);
      iot_data_free (ctx.vector);
    }
  }
  iot_data_free (found);
  return result;
}

static inline bool iot_data_vector_counted (iot_data_type_t etype, iot_data_type_t type, bool castable)
{
  return (etype == type) || (!castable && (type == IOT_DATA_MULTI)) || (castable && (etype <= IOT_DATA_BOOL));
}

// Count elements of a type. If recursing, contained vectors are walked and contained arrays are treated as
// last dimension slices (as by iot_data_vector_dimensions), so their elements are counted.

static uint32_t iot_data_vector_elements (const iot_data_t * vector, iot_data_type_t type, bool recurse, bool castable)
{
  uint32_t count = 0;
  iot_data_vector_iter_t iter;
  iot_data_vector_iter (vector, &iter);
  while (iot_data_vector_iter_next (&iter))
  {
    const iot_data_t * element = iot_data_vector_iter_value (&iter);
    if (element)
    {
      iot_data_type_t etype = element->type;
      if (recurse && (etype == IOT_DATA_VECTOR))
      {
        count += iot_data_vector_elements (element, type, true, castable);
      }
      else if (recurse && (etype == IOT_DATA_ARRAY))
      {
        if (iot_data_vector_counted (element->element_type, type, castable)) count += ((const iot_data_array_t*) element)->length;
      }
      else if (iot_data_vector_counted (etype, type, castable))
      {
        count++;
      }
    }
  }
  return count;
}

uint32_t iot_data_vector_element_count (const iot_data_t * vector, iot_data_type_t type, bool recurse)
{
  assert (vector && (vector->type == IOT_DATA_VECTOR));
  return iot_data_vector_elements (vector, type, recurse, false);
}

static uint32_t iot_data_vector_copy_to_array (const iot_data_t * vector, iot_data_type_t type, uint8_t ** ptr, uint32_t esize, bool recurse)
{
  uint32_t copied = 0u;
  iot_data_vector_iter_t iter;
  iot_data_vector_iter (vector, &iter);
  while (iot_data_vector_iter_next (&iter))
  {
    const iot_data_t * element = iot_data_vector_iter_value (&iter);
    if (element)
    {
      if (recurse && (element->type == IOT_DATA_VECTOR))
      {
        copied += iot_data_vector_copy_to_array (element, type, ptr, esize, true);
      }
      else if (recurse && (element->type == IOT_DATA_ARRAY))
      {
        uint32_t count = iot_data_array_cast_to ((const iot_data_array_t*) element, type, *ptr, false);
        *ptr += count * esize;
        copied += count;
      }
      else if (iot_data_cast (element, type, *ptr))
      {
        *ptr += esize;
        copied++;
      }
    }
  }
  return copied;
}

static void iot_data_vector_copy_to_vector (const iot_data_t * from, iot_data_t * to, uint32_t * index, bool recurse)
{
  iot_data_vector_iter_t iter;
  iot_data_vector_iter (from, &iter);
  while (iot_data_vector_iter_next (&iter))
  {
    const iot_data_t * element = iot_data_vector_iter_value (&iter);
    if (element)
    {
      if (recurse && (element->type == IOT_DATA_VECTOR))
      {
        iot_data_vector_copy_to_vector (element, to, index, true);
      }
      else if (recurse && (element->type == IOT_DATA_ARRAY))
      {
        const iot_data_array_t * array = (const iot_data_array_t*) element;
        iot_data_type_t atype = element->element_type;
        iot_data_type_t vtype = (to->element_type == IOT_DATA_MULTI) ? atype : to->element_type;
        uint32_t asize = iot_data_type_sizes[atype];
        for (uint32_t i = 0; i < array->length; i++)
        {
          iot_data_union_t in; // Copied as array elements are only aligned for their own type
          iot_data_union_t out = { .ui64 = 0 };
          memcpy (&in, (const uint8_t*) array->data + i * asize, asize);
          if (iot_data_cast_val (in, &out, atype, vtype)) iot_data_vector_add (to, (*index)++, iot_data_alloc_union (out, vtype));
        }
      }
      else
      {
        // Elements referenced if any type allowed, as cannot be transformed to IOT_DATA_MULTI
        iot_data_t * val = (to->element_type == IOT_DATA_MULTI) ? iot_data_add_ref (element) : iot_data_transform (element, to->element_type);
        if (val) iot_data_vector_add (to, (*index)++, val);
      }
    }
  }
}

iot_data_t * iot_data_vector_to_array (const iot_data_t * vector, iot_data_type_t type, bool recurse)
{
  assert (vector && (vector->type == IOT_DATA_VECTOR) && (type <= IOT_DATA_BOOL));
  uint32_t vsize = iot_data_vector_elements (vector, type, recurse, true);
  void * data = NULL;
  uint32_t asize = 0u;

  if (vsize)
  {
    uint32_t esize = iot_data_type_sizes[type];
    data = calloc (vsize, esize);
    uint8_t * ptr = data;
    asize = iot_data_vector_copy_to_array (vector, type, &ptr, esize, recurse);
    if (asize == 0)
    {
      free (data);
      data = NULL;
    }
  }
  return iot_data_alloc_array (data, asize, type, IOT_DATA_TAKE);
}

iot_data_t * iot_data_vector_to_list (const iot_data_t * vector, const iot_data_type_t type)
{
  assert (vector && (vector->type == IOT_DATA_VECTOR));
  iot_data_t * list = iot_data_alloc_typed_list (type);
  iot_data_vector_iter_t iter;
  iot_data_vector_iter (vector, &iter);
  while (iot_data_vector_iter_next (&iter))
  {
    const iot_data_t * entry = iot_data_vector_iter_value (&iter);
    if (entry && (type == IOT_DATA_MULTI || entry->type == type))
    {
      iot_data_list_head_push (list, iot_data_add_ref (entry));
    }
  }
  return list;
}

iot_data_t * iot_data_vector_to_vector (const iot_data_t * vector, iot_data_type_t type, bool recurse)
{
  assert (vector && (vector->type == IOT_DATA_VECTOR));
  uint32_t size = iot_data_vector_elements (vector, type, recurse, type != IOT_DATA_MULTI); // For IOT_DATA_MULTI count all elements
  void * to = iot_data_alloc_typed_vector (size, type);

  if (size)
  {
    uint32_t index = 0u;
    iot_data_vector_copy_to_vector (vector, to, &index, recurse);
    ((iot_data_vector_t*) to)->size = index;
  }
  return to;
}

void iot_data_map_iter (const iot_data_t * map, iot_data_map_iter_t * iter)
{
  assert (iter && map && map->type == IOT_DATA_MAP);
  iter->_map = (const iot_data_map_t*) map;
  iter->_node = NULL;
}

static inline iot_node_t * iot_node_start (iot_node_t * node)
{
  if (node) while (node->left) node = node->left;
  return node;
}

extern void iot_data_map_empty (iot_data_t * map)
{
  assert (map && (map->type == IOT_DATA_MAP));
  iot_data_map_t * mp = (iot_data_map_t*) map;
  iot_node_free (mp, mp->tree); // Free whole tree, rather than removing and rebalancing for each key
  mp->tree = NULL;
  mp->size = 0u;
  map->hash = 0u;
  iot_data_set_rehash (map, false);
}

bool iot_data_map_iter_next (iot_data_map_iter_t * iter)
{
  assert (iter);
  iter->_node = (iter->_node) ? iot_node_next (iter->_node) : iot_node_start (iter->_map->tree);
  return (iter->_node != NULL);
}

bool iot_data_map_iter_has_next (const iot_data_map_iter_t * iter)
{
  assert (iter && iter->_map);
  return (iter->_node) ? (iot_node_next (iter->_node) != NULL) : (iter->_map->tree != NULL);
}

static inline iot_node_t * iot_node_end (iot_node_t * node)
{
  if (node) while (node->right) node = node->right;
  return node;
}

const iot_data_t * iot_data_map_start (iot_data_t * map)
{
  assert (map);
  const iot_node_t * node = iot_node_start (((iot_data_map_t*) map)->tree);
  return node ? node->value : NULL;
}

void * iot_data_map_start_pointer (iot_data_t * map)
{
  const iot_data_t * value = iot_data_map_start (map);
  return value ? iot_data_pointer (value) : NULL;
}

const iot_data_t * iot_data_map_end (iot_data_t * map)
{
  assert (map);
  const iot_node_t * node = iot_node_end (((iot_data_map_t*) map)->tree);
  return node ? node->value : NULL;
}

void * iot_data_map_end_pointer (iot_data_t * map)
{
  const iot_data_t * value = iot_data_map_end (map);
  return value ? iot_data_pointer (value) : NULL;
}

bool iot_data_map_iter_prev (iot_data_map_iter_t * iter)
{
  assert (iter);
  iter->_node = (iter->_node) ? iot_node_prev (iter->_node) : iot_node_end (iter->_map->tree);
  return (iter->_node != NULL);
}

const iot_data_t * iot_data_map_iter_key (const iot_data_map_iter_t * iter)
{
  assert (iter);
  return (iter->_node) ? iter->_node->key : NULL;
}

const iot_data_t * iot_data_map_iter_value (const iot_data_map_iter_t * iter)
{
  assert (iter);
  return iter->_node ? iter->_node->value : NULL;
}

iot_data_t * iot_data_map_iter_replace_value (const iot_data_map_iter_t * iter, iot_data_t *value)
{
  assert (iter && iter->_map && value && (iter->_map->base.element_type == IOT_DATA_MULTI || iter->_map->base.element_type == value->type));
  iot_data_t * res = (iter->_node) ? iter->_node->value : NULL;
  if (res)
  {
    iter->_node->value = value;
  }
  else
  {
    iot_data_free (value);
  }
  return res;
}

const char * iot_data_map_iter_string_key (const iot_data_map_iter_t * iter)
{
  assert (iter);
  return (iter->_node) ? iot_data_string (iot_data_map_iter_key (iter)) : NULL;
}

const char * iot_data_map_iter_string_value (const iot_data_map_iter_t * iter)
{
  assert (iter);
  return (iter->_node) ? iot_data_string (iot_data_map_iter_value (iter)) : NULL;
}

void * iot_data_map_iter_pointer_value (const iot_data_map_iter_t * iter)
{
  assert (iter);
  return (iter->_node) ? iot_data_pointer (iot_data_map_iter_value (iter)) : NULL;
}

bool iot_data_map_iter_bool_value (const iot_data_map_iter_t * iter)
{
  assert (iter);
  return (iter->_node) ? iot_data_bool (iot_data_map_iter_value (iter)) : false;
}

void iot_data_array_iter (const iot_data_t * array, iot_data_array_iter_t * iter)
{
  assert (iter && array && (array->type == IOT_DATA_ARRAY || array->type == IOT_DATA_BINARY));
  iter->_array = (const iot_data_array_t*) array;
  iter->_index = iter->_array->length;
}

bool iot_data_array_iter_next (iot_data_array_iter_t * iter)
{
  assert (iter);
  iter->_index = (iter->_index < iter->_array->length) ? iter->_index + 1 : 0;
  return (iter->_index < iter->_array->length);
}

bool iot_data_array_iter_has_next (const iot_data_array_iter_t * iter)
{
  assert (iter);
  return (iter->_index == iter->_array->length) ? (iter->_array->length > 0u) : (iter->_index + 1u < iter->_array->length);
}

bool iot_data_array_iter_prev (iot_data_array_iter_t * iter)
{
  assert (iter);
  iter->_index = (iter->_index != 0) ? iter->_index - 1 : iter->_array->length;
  return (iter->_index < iter->_array->length);
}

uint32_t iot_data_array_iter_index (const iot_data_array_iter_t * iter)
{
  assert (iter);
  return iter->_index;
}

const void * iot_data_array_iter_value (const iot_data_array_iter_t * iter)
{
  assert (iter && iter->_array);
  return (iter->_index < iter->_array->length) ? ((uint8_t*) (iter->_array->data) + (iter->_index) * iot_data_type_sizes[iter->_array->base.element_type]) : NULL;
}

void iot_data_vector_iter (const iot_data_t * vector, iot_data_vector_iter_t * iter)
{
  assert (iter && vector && vector->type == IOT_DATA_VECTOR);
  iter->_vector = (const iot_data_vector_t*) vector;
  iter->_index = iter->_vector->size;
}

bool iot_data_vector_iter_next (iot_data_vector_iter_t * iter)
{
  assert (iter);
  iter->_index = (iter->_index < iter->_vector->size) ? iter->_index + 1 : 0;
  return (iter->_index < iter->_vector->size);
}

bool iot_data_vector_iter_has_next (const iot_data_vector_iter_t * iter)
{
  return (iter->_index == iter->_vector->size) ? (iter->_vector->size > 0u) : (iter->_index + 1u < iter->_vector->size);
}

bool iot_data_vector_iter_prev (iot_data_vector_iter_t * iter)
{
  assert (iter);
  iter->_index = (iter->_index != 0) ? iter->_index - 1 : iter->_vector->size;
  return (iter->_index < iter->_vector->size);
}

uint32_t iot_data_vector_iter_index (const iot_data_vector_iter_t * iter)
{
  assert (iter);
  return iter->_index;
}

const iot_data_t * iot_data_vector_iter_value (const iot_data_vector_iter_t * iter)
{
  assert (iter);
  return (iter->_index < iter->_vector->size) ? iter->_vector->values[iter->_index] : NULL;
}

const char * iot_data_vector_iter_string_value (const iot_data_vector_iter_t * iter)
{
  assert (iter);
  const iot_data_t * data = iot_data_vector_iter_value (iter);
  return data ? iot_data_string (data) : NULL;
}

void * iot_data_vector_iter_pointer_value (const iot_data_vector_iter_t * iter)
{
  assert (iter);
  const iot_data_t * data = iot_data_vector_iter_value (iter);
  return data ? iot_data_pointer (data) : NULL;
}

iot_data_t * iot_data_vector_iter_replace_value (const iot_data_vector_iter_t * iter, iot_data_t * value)
{
  assert (iter && iter->_vector && value && (iter->_vector->base.element_type == IOT_DATA_MULTI || iter->_vector->base.element_type == value->type));
  iot_data_t * res = NULL;
  iot_data_vector_t * vector = (iot_data_vector_t*) iter->_vector;
  if (iter->_index < vector->size)
  {
    res = vector->values[iter->_index];
    iot_data_hash_remove (&vector->base, res);
    iot_data_hash_add (&vector->base, value);
    vector->values[iter->_index] = value;
  }
  else
  {
    iot_data_free (value);
  }
  return res;
}

const char * iot_data_vector_iter_string (const iot_data_vector_iter_t * iter)
{
  assert (iter);
  return iot_data_vector_iter_string_value (iter);
}

const iot_data_t * iot_data_vector_find (const iot_data_t * vector, iot_data_cmp_fn cmp, const void * arg)
{
  assert (vector && cmp);
  const iot_data_t * result = NULL;
  iot_data_vector_iter_t iter;
  iot_data_vector_iter (vector, &iter);
  while (iot_data_vector_iter_next (&iter))
  {
    result = iot_data_vector_iter_value (&iter);
    if (cmp (result, arg)) break;
    result = NULL;
  }
  return result;
}

static size_t iot_data_repr_size (char c)
{
  static uint8_t size_map[] =
  {
    6, 6, 6, 6, 6, 6, 6, 6, 2, 2, 2, 6, 2, 2, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6,
    1, 1, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1
  };
  return size_map[(uint8_t) c];
}

void iot_data_holder_realloc (iot_string_holder_t * holder, size_t required)
{
  size_t inc = holder->size; // Double size, so number of reallocations is logarithmic in output size
  if (inc < required) inc = required;
  holder->size += inc;
  holder->free += inc;
  holder->str = realloc (holder->str, holder->size);
}

void iot_data_strcat_escape (iot_string_holder_t * holder, const char * add, bool escape)
{
  assert (add);
  size_t len = strlen (add);
  size_t adj_len = len;
  size_t i;
  if (escape)
  {
    adj_len = 0;
    for (i = 0; i < len; i++)
    {
      adj_len += iot_data_repr_size (add[i]);
    }
  }
  if (holder->free < adj_len)
  {
    iot_data_holder_realloc (holder, adj_len);
  }
  if (len == adj_len)
  {
    strcpy (holder->str + holder->size - holder->free - 1, add);
  }
  else
  {
    static const char * hex = "0123456789abcdef";
    assert (holder->str[holder->size - holder->free - 1] == '\0'); // Terminator at tracked length (strlen would make appends quadratic)
    uint8_t * ptr = (uint8_t*) holder->str + holder->size - holder->free - 1;
    for (i = 0; i < len; i++)
    {
      uint8_t c = add[i];
      switch (iot_data_repr_size (c))
      {
        case 1:
          *ptr++ = c;
          break;
        case 2:
          *ptr++ = '\\';
          switch (c)
          {
            case '\b': *ptr++ = 'b'; break;
            case '\f': *ptr++ = 'f'; break;
            case '\n': *ptr++ = 'n'; break;
            case '\r': *ptr++ = 'r'; break;
            case '\t': *ptr++ = 't'; break;
            case '\"': *ptr++ = '\"'; break;
            case '\\': *ptr++ = '\\'; break;
            default: break;
          }
          break;
        default: // 6
          *ptr++ = '\\';
          *ptr++ = 'u';
          *ptr++ = '0';
          *ptr++ = '0';
          *ptr++ = (c & 0x10u) ? '1' : '0';
          *ptr++ = hex[c & 0x0fu];
          break;
      }
    }
    *ptr = '\0';
  }
  holder->free -= adj_len;
}

iot_data_t * iot_data_copy (const iot_data_t * data)
{
  iot_data_t * ret = NULL;

  if (data == NULL) return ret;
  if (data->constant) return (iot_data_t*) data;

  switch (data->type)
  {
    case IOT_DATA_STRING:
    {
      const iot_data_value_t * val = (const iot_data_value_t *) data;
      ret = iot_data_alloc_string (val->value.str, val->base.release ? IOT_DATA_COPY : IOT_DATA_REF);
      break;
    }
    case IOT_DATA_BINARY:
    case IOT_DATA_ARRAY:
    {
      const iot_data_array_t * array = (const iot_data_array_t *) data;
      ret = iot_data_alloc_array (array->data, array->length, array->base.element_type, array->base.release ? IOT_DATA_COPY : IOT_DATA_REF);
      ret->type = data->type; // May be binary or array
      break;
    }
    case IOT_DATA_MAP:
    {
      iot_data_map_iter_t iter;
      ret = iot_data_alloc_typed_map (data->key_type, data->element_type);
      iot_data_map_iter (data, &iter);
      while (iot_data_map_iter_next (&iter))
      {
        iot_data_t * key = iot_data_copy (iot_data_map_iter_key (&iter));
        iot_data_t * value = iot_data_copy (iot_data_map_iter_value (&iter));
        iot_data_map_add (ret, key, value);
      }
      break;
    }
    case IOT_DATA_VECTOR:
    {
      iot_data_vector_iter_t iter;
      ret = iot_data_alloc_typed_vector (iot_data_vector_size (data), data->element_type);
      iot_data_vector_iter (data, &iter);
      while (iot_data_vector_iter_next (&iter))
      {
        iot_data_t * val = iot_data_copy (iot_data_vector_iter_value (&iter));
        iot_data_vector_add (ret, iter._index, val);
      }
      break;
    }
    case IOT_DATA_LIST:
    {
      iot_data_list_iter_t iter;
      ret = iot_data_alloc_typed_list (data->element_type);
      iot_data_list_iter (data, &iter);
      while (iot_data_list_iter_next (&iter))
      {
        iot_data_t * val = iot_data_copy (iot_data_list_iter_value (&iter));
        iot_data_list_head_push (ret, val);
      }
      break;
    }
    case IOT_DATA_POINTER: return iot_data_add_ref (data); // Shared, so keeps its metadata
    default: // basic types
    {
      iot_data_value_t * val = iot_data_value_alloc (data->type, false);
      val->value.ui64 = (((const iot_data_value_t*) data)->value.ui64);
      val->base.hash = data->hash;
      ret = (iot_data_t*) val;
    }
  }
  ret->base.meta = iot_data_add_ref (data->base.meta);
  return ret;
}

extern bool iot_typecode_equal (const iot_typecode_t * tc1, const iot_typecode_t * tc2)
{
  if (tc1 == tc2) return true;
  if (tc1 == NULL || tc2 == NULL) return false;
  bool ret = (tc1->type == tc2->type);
  if (ret && ((tc1->type >= IOT_DATA_ARRAY) && (tc1->type <= IOT_DATA_MULTI))) ret = (tc1->element_type == tc2->element_type);
  if (ret && (tc1->type == IOT_DATA_MAP)) ret = (tc1->key_type == tc2->key_type);
  return ret;
}

extern bool iot_data_matches (const iot_data_t * data, const iot_typecode_t * tc)
{
  assert (data);
  iot_typecode_t dtc = { .type = data->type, .element_type = data->element_type, .key_type = data->key_type };
  return iot_typecode_equal (tc, &dtc);
}

extern void iot_data_typecode (const iot_data_t * data, iot_typecode_t * tc)
{
  assert (data && tc);
  tc->type = data->type;
  tc->element_type = data->element_type;
  tc->key_type = data->key_type;
}

extern iot_data_t * iot_data_shallow_copy (const iot_data_t * src)
{
  iot_data_t * result;
  assert (src);
  switch (src->type)
  {
    case IOT_DATA_MAP:
    {
      result = iot_data_alloc_typed_map (src->key_type, src->element_type);
      iot_data_map_iter_t iter;
      iot_data_map_iter (src, &iter);
      while (iot_data_map_iter_next (&iter))
      {
        iot_data_map_add (result, iot_data_add_ref (iot_data_map_iter_key (&iter)), iot_data_add_ref (iot_data_map_iter_value (&iter)));
      }
      break;
    }
    case IOT_DATA_VECTOR:
    {
      uint32_t size = iot_data_vector_size (src);
      result = iot_data_alloc_typed_vector (size, src->element_type);
      for (uint32_t i = 0; i < size; i++)
      {
        iot_data_vector_add (result, i, iot_data_add_ref (iot_data_vector_get (src, i)));
      }
      break;
    }
    case IOT_DATA_LIST:
    {
      result = iot_data_alloc_typed_list (src->element_type);
      iot_data_list_iter_t iter;
      iot_data_list_iter (src, &iter);
      while (iot_data_list_iter_next (&iter))
      {
        iot_data_list_head_push (result, iot_data_add_ref (iot_data_list_iter_value (&iter)));
      }
      break;
    }
    default:
    {
      result = iot_data_add_ref (src);
      break;
    }
  }
  return result;
}

// Path traversal functions. Paths are lists of map keys and vector indexes, traversed from head to tail.

static bool iot_data_path_valid (const iot_data_t * data, const iot_data_t * index)
{
  // Returns whether index (map key or vector index) can be applied to data
  if (data == NULL) return false;
  if (data->type == IOT_DATA_MAP) return true;
  return (data->type == IOT_DATA_VECTOR) && (iot_data_ui32 (index) < iot_data_vector_size (data));
}

static const iot_data_t * iot_data_path_get (const iot_data_t * data, const iot_data_t * index)
{
  return (data->type == IOT_DATA_MAP) ? iot_data_map_get (data, index) : iot_data_vector_get (data, iot_data_ui32 (index));
}

static void iot_data_path_set (iot_data_t * data, const iot_data_t * index, iot_data_t * val)
{
  (data->type == IOT_DATA_MAP) ? iot_data_map_add (data, iot_data_add_ref (index), val) : iot_data_vector_add (data, iot_data_ui32 (index), val);
}

static inline bool iot_data_path_last (const iot_data_list_iter_t * iter)
{
  iot_data_list_iter_t peek = *iter;
  return ! iot_data_list_iter_prev (&peek);
}

extern const iot_data_t * iot_data_get_at (const iot_data_t * data, const iot_data_t * path)
{
  assert (data && path);
  iot_data_list_iter_t iter;
  iot_data_list_iter (path, &iter);
  while (data && iot_data_list_iter_prev (&iter))
  {
    const iot_data_t * index = iot_data_list_iter_value (&iter);
    data = iot_data_path_valid (data, index) ? iot_data_path_get (data, index) : NULL;
  }
  return data;
}

extern void iot_data_list_empty (iot_data_t * list)
{
  iot_data_t * element;
  while ((element = iot_data_list_head_pop (list))) iot_data_free (element);
}

static iot_data_t * iot_data_add_at_iter (const iot_data_t * data, iot_data_list_iter_t iter, iot_data_t * val)
{
  if (! iot_data_list_iter_prev (&iter)) return val;
  const iot_data_t * index = iot_data_list_iter_value (&iter);
  if (! iot_data_path_valid (data, index)) return NULL;
  iot_data_t * next = iot_data_add_at_iter (iot_data_path_get (data, index), iter, val);
  iot_data_t * result = NULL;
  if (next)
  {
    result = iot_data_shallow_copy (data);
    iot_data_path_set (result, index, next);
  }
  return result;
}

extern iot_data_t * iot_data_add_at (const iot_data_t * data, const iot_data_t * path, iot_data_t * val)
{
  assert (data && path && val);
  iot_data_list_iter_t iter;
  iot_data_list_iter (path, &iter);
  iot_data_t * result = iot_data_add_at_iter (data, iter, val);
  if (result == NULL) iot_data_free (val); // Path not matched
  return result;
}

static iot_data_t * iot_data_remove_at_iter (const iot_data_t * data, iot_data_list_iter_t iter)
{
  iot_data_t * result = iot_data_shallow_copy (data);
  if (iot_data_list_iter_prev (&iter))
  {
    const iot_data_t * index = iot_data_list_iter_value (&iter);
    if (iot_data_path_valid (data, index)) // If path not matched, nothing removed
    {
      if (! iot_data_path_last (&iter))
      {
        const iot_data_t * next = iot_data_path_get (data, index);
        if (next) iot_data_path_set (result, index, iot_data_remove_at_iter (next, iter));
      }
      else if (data->type == IOT_DATA_MAP)
      {
        iot_data_map_remove (result, index);
      }
      else
      {
        iot_data_vector_add (result, iot_data_ui32 (index), NULL);
        iot_data_vector_compact (result);
      }
    }
  }
  return result;
}

extern iot_data_t * iot_data_remove_at (const iot_data_t * data, const iot_data_t * path)
{
  assert (data && path);
  iot_data_list_iter_t iter;
  iot_data_list_iter (path, &iter);
  return iot_data_remove_at_iter (data, iter);
}

static iot_data_t * iot_data_update_at_iter (const iot_data_t * data, iot_data_list_iter_t iter, iot_data_update_fn fn, void * arg)
{
  if (! iot_data_list_iter_prev (&iter)) return fn (data, arg);
  iot_data_t * result = iot_data_shallow_copy (data);
  const iot_data_t * index = iot_data_list_iter_value (&iter);
  if (iot_data_path_valid (data, index)) // If path not matched, nothing updated
  {
    const iot_data_t * next = iot_data_path_get (data, index);
    if (next) iot_data_path_set (result, index, iot_data_update_at_iter (next, iter, fn, arg));
  }
  return result;
}

extern iot_data_t * iot_data_update_at (const iot_data_t * data, const iot_data_t * path, iot_data_update_fn fn, void * arg)
{
  assert (data && path && fn);
  iot_data_list_iter_t iter;
  iot_data_list_iter (path, &iter);
  return iot_data_update_at_iter (data, iter, fn, arg);
}

iot_data_type_t iot_data_restricted_element_type (const iot_data_t * data)
{
  assert (data && (data->type == IOT_DATA_VECTOR || data->type == IOT_DATA_LIST || data->type == IOT_DATA_ARRAY || data->type == IOT_DATA_MAP));
  iot_data_type_t restricted_type = data->element_type;
  if (restricted_type != IOT_DATA_MULTI || data->type == IOT_DATA_ARRAY) goto done;
  iot_data_type_t found = IOT_DATA_INVALID;
  iot_data_iter_t iter;
  iot_data_iter (data, &iter);
  while (iot_data_iter_next (&iter))
  {
    const iot_data_t * value = iot_data_iter_value (&iter);
    if (value == NULL) continue; // Empty vector slot
    if (found == IOT_DATA_INVALID)
    {
      found = value->type;
    }
    else if (value->type != found)
    {
      found = IOT_DATA_MULTI;
      break;
    }
  }
  if (found != IOT_DATA_INVALID) restricted_type = found;
done:
  return restricted_type;
}

void iot_data_restrict_element (iot_data_t *data)
{
  assert (data);
  switch (data->type)
  {
    case IOT_DATA_MAP:
    case IOT_DATA_VECTOR:
    case IOT_DATA_LIST:
      data->element_type = iot_data_restricted_element_type (data);
      break;
    default:
      break;
  }
}

/* Red/Black binary tree manipulation functions. Implements iot_data_map_t.
 *
 * https://algorithmtutor.com/Data-Structures/Tree/Red-Black-Trees/
 *
 * Note that the logic regards NULL nodes as Black. So all colour get/set operations
 * need checking for node being NULL.
 */

static inline iot_node_colour_t iot_node_colour (const iot_node_t * node)
{
  return node ? node->colour : IOT_NODE_BLACK;
}

static inline void iot_node_set_colour (iot_node_t * node, iot_node_colour_t colour)
{
  if (node) node->colour = colour;
}

#define IS_BLACK(n) (iot_node_colour (n) == IOT_NODE_BLACK)
#define IS_RED(n) (iot_node_colour (n) == IOT_NODE_RED)
#define IS_LEFT_BLACK(n) ((n) == NULL || IS_BLACK ((n)->left))
#define IS_RIGHT_BLACK(n) ((n) == NULL || IS_BLACK ((n)->right))
#define IS_LEFT(n) ((n) == (n)->parent->left)
#define IS_RIGHT(n) ((n) == (n)->parent->right)

static inline iot_node_t * iot_node_grandparent (const iot_node_t * node)
{
  return (node && node->parent) ? node->parent->parent : NULL;
}

static inline iot_node_t * iot_node_uncle (const iot_node_t * node)
{
  iot_node_t * gp = iot_node_grandparent (node);
  return gp ? ((node->parent == gp->left) ? gp->right : gp->left) : NULL;
}

static inline iot_node_t * iot_node_alloc (iot_node_t * parent, iot_data_t * key, iot_data_t * value)
{
  iot_node_t * node = iot_data_alloc_from_heap ? calloc (1, IOT_DATA_BLOCK_SIZE) : iot_data_alloc_block ();
  node->heap = iot_data_alloc_from_heap;
  node->value = value;
  node->key = key;
  node->parent = parent;
  node->colour = IOT_NODE_RED;
  return node;
}

static inline void iot_node_delete (iot_node_t * node)
{
  iot_data_free (node->key);
  node->heap ? free (node) : iot_data_block_free (node);
}

static inline iot_node_t * iot_node_minimum (iot_node_t * node)
{
  while (node->left) node = node->left;
  return node;
}

static void iot_node_ror (iot_data_map_t * map, iot_node_t * x)
{
  iot_node_t * y = x->left;
  x->left = y->right;
  if (y->right) y->right->parent = x;
  y->parent = x->parent;
  if (x->parent == NULL) map->tree = y;
  else if (x == x->parent->right) x->parent->right = y;
  else x->parent->left = y;
  y->right = x;
  x->parent = y;
}

static void iot_node_rol (iot_data_map_t * map, iot_node_t * x)
{
  iot_node_t * y = x->right;
  x->right = y->left;
  if (y->left) y->left->parent = x;
  y->parent = x->parent;
  if (x->parent == NULL) map->tree = y;
  else if (IS_LEFT (x)) x->parent->left = y;
  else x->parent->right = y;
  y->left = x;
  x->parent = y;
}

static void iot_node_insert_balance (iot_data_map_t * map, iot_node_t * k)
{
  while (IS_RED (k->parent))
  {
    iot_node_t * u = iot_node_uncle (k);
    if (k->parent == k->parent->parent->right)
    {
      if (IS_RED (u)) // case 3.1
      {
        u->colour = IOT_NODE_BLACK;
        k->parent->colour = IOT_NODE_BLACK;
        k->parent->parent->colour = IOT_NODE_RED;
        k = k->parent->parent;
      }
      else
      {
        if (IS_LEFT (k)) // case 3.2.2
        {
          k = k->parent;
          iot_node_ror (map, k);
        }
        // case 3.2.1
        k->parent->colour = IOT_NODE_BLACK;
        k->parent->parent->colour = IOT_NODE_RED;
        iot_node_rol (map, k->parent->parent);
      }
    }
    else
    {
      if (IS_RED (u)) // case 3.1
      {
        u->colour = IOT_NODE_BLACK;
        k->parent->colour = IOT_NODE_BLACK;
        k->parent->parent->colour = IOT_NODE_RED;
        k = k->parent->parent;
      }
      else
      {
        if (IS_RIGHT (k)) // case 3.2.2
        {
          k = k->parent;
          iot_node_rol (map, k);
        }
        // case 3.2.1
        k->parent->colour = IOT_NODE_BLACK;
        k->parent->parent->colour = IOT_NODE_RED;
        iot_node_ror (map, k->parent->parent);
      }
    }
    if (k == map->tree) break;
  }
  map->tree->colour = IOT_NODE_BLACK;
}

static void iot_node_remove_balance (iot_data_map_t * map, iot_node_t * x, iot_node_t * parent)
{
  // Note that x may be NULL (removed black leaf), so its parent is passed explicitly
  while (x != map->tree && IS_BLACK (x))
  {
    iot_node_t * s;
    if (x == parent->left)
    {
      s = parent->right;
      if (IS_RED (s)) // case 3.1
      {
        s->colour = IOT_NODE_BLACK;
        parent->colour = IOT_NODE_RED;
        iot_node_rol (map, parent);
        s = parent->right;
      }
      if (IS_LEFT_BLACK (s) && IS_RIGHT_BLACK (s)) // case 3.2
      {
        iot_node_set_colour (s, IOT_NODE_RED);
        x = parent;
        parent = x->parent;
      }
      else
      {
        if (IS_BLACK (s->right)) // case 3.3
        {
          iot_node_set_colour (s->left, IOT_NODE_BLACK);
          iot_node_set_colour (s, IOT_NODE_RED);
          iot_node_ror (map, s);
          s = parent->right;
        }
        // case 3.4
        iot_node_set_colour (s, iot_node_colour (parent));
        parent->colour = IOT_NODE_BLACK;
        if (s) iot_node_set_colour (s->right, IOT_NODE_BLACK);
        iot_node_rol (map, parent);
        x = map->tree;
      }
    }
    else
    {
      s = parent->left;
      if (IS_RED (s)) // case 3.1
      {
        s->colour = IOT_NODE_BLACK;
        parent->colour = IOT_NODE_RED;
        iot_node_ror (map, parent);
        s = parent->left;
      }
      if (IS_RIGHT_BLACK (s) && IS_LEFT_BLACK (s)) // case 3.2
      {
        iot_node_set_colour (s, IOT_NODE_RED);
        x = parent;
        parent = x->parent;
      }
      else
      {
        if (IS_BLACK (s->left)) // case 3.3
        {
          iot_node_set_colour (s->right, IOT_NODE_BLACK);
          iot_node_set_colour (s, IOT_NODE_RED);
          iot_node_rol (map, s);
          s = parent->left;
        }
        // case 3.4
        iot_node_set_colour (s, iot_node_colour (parent));
        parent->colour = IOT_NODE_BLACK;
        if (s) iot_node_set_colour (s->left, IOT_NODE_BLACK);
        iot_node_ror (map, parent);
        x = map->tree;
      }
    }
  }
  iot_node_set_colour (x, IOT_NODE_BLACK);
}

static inline iot_node_t * iot_node_find (const iot_node_t * node, const iot_data_t * key)
{
  while (node)
  {
    int cmp = iot_data_cmp (node->key, key, false);
    if (cmp == 0) break;
    node = (cmp > 0) ? node->left : node->right;
  }
  return (iot_node_t*) node;
}


static void iot_node_transplant (iot_data_map_t * map, iot_node_t * u, iot_node_t * v)
{
  if (u->parent == NULL) map->tree = v;
  else if (IS_LEFT (u)) u->parent->left = v;
  else u->parent->right = v;
  if (v) v->parent = u->parent;
}

static iot_data_t * iot_node_remove (iot_data_map_t * map, const iot_data_t * key)
{
  iot_data_t * val = NULL;
  iot_node_t * z = iot_node_find (map->tree, key);
  if (z)
  {
    iot_node_t * x;
    iot_node_t * x_parent = z->parent; // Parent of x, tracked as x may be NULL
    iot_node_t * y = z;
    iot_node_colour_t col = y->colour;
    if (z->left == NULL)
    {
      x = z->right;
      iot_node_transplant (map, z, z->right);
    }
    else if (z->right == NULL)
    {
      x = z->left;
      iot_node_transplant (map, z, z->left);
    }
    else
    {
      y = iot_node_minimum (z->right);
      col = y->colour;
      x = y->right;
      if (y->parent == z)
      {
        x_parent = y;
        if (x) x->parent = y;
      }
      else
      {
        x_parent = y->parent;
        iot_node_transplant (map, y, y->right);
        y->right = z->right;
        y->right->parent = y;
      }
      iot_node_transplant (map, z, y);
      y->left = z->left;
      y->left->parent = y;
      y->colour = z->colour;
    }
    if (col == IOT_NODE_BLACK) iot_node_remove_balance (map, x, x_parent);
    val = z->value;
    iot_node_delete (z);
  }
  return val;
}

// Add key and value with a single tree walk, either inserting a new node or, if the key is in use and replace is set,
// replacing the existing value. Returns whether a new node was inserted. If not, key and value are not used.

static bool iot_node_add (iot_data_map_t * map, iot_data_t * key, iot_data_t * value, bool replace)
{
  iot_node_t * parent = NULL;
  iot_node_t * node = map->tree;
  int cmp = 0;
  while (node)
  {
    cmp = iot_data_cmp (key, node->key, false);
    if (cmp == 0)
    {
      if (replace) // Map hash only covers keys, so unchanged
      {
        iot_data_free (key);
        iot_data_free (node->value);
        node->value = value;
      }
      return false;
    }
    parent = node;
    node = (cmp < 0) ? node->left : node->right;
  }
  node = iot_node_alloc (parent, key, value);
  if (parent == NULL)
  {
    map->tree = node;
    node->colour = IOT_NODE_BLACK;
  }
  else
  {
    if (cmp < 0) parent->left = node; else parent->right = node;
    if (parent->parent) iot_node_insert_balance (map, node);
  }
  map->size++;
  iot_data_hash_add (&map->base, key);
  return true;
}

static void iot_node_free (iot_data_map_t * map, iot_node_t * node)
{
  if (node)
  {
    iot_node_free (map, node->left);
    iot_node_free (map, node->right);
    iot_data_free (node->value);
    iot_node_delete (node);
  }
}

static iot_node_t * iot_node_next (iot_node_t * iter)
{
  if (iter->right)
  {
    // Right then left to the end
    for (iter = iter->right; iter->left != NULL; iter = iter->left);
  }
  else
  {
    // While the right child, chain up parent link
    iot_node_t * n = iter->parent;
    while (n && iter == n->right)
    {
      iter = n;
      n = n->parent;
    }
    iter = n;
  }
  return iter;
}

static iot_node_t * iot_node_prev (iot_node_t * iter)
{
  if (iter->left)
  {
    // Left then right to the end
    for (iter = iter->left; iter->right != NULL; iter = iter->right);
  }
  else
  {
    // While the left child, chain up parent link
    iot_node_t * n = iter->parent;
    while (n && iter == n->left)
    {
      iter = n;
      n = n->parent;
    }
    iter = n;
  }
  return iter;
}

#ifndef NDEBUG

static void iot_node_dump (iot_node_t * node, const char * msg)
{
  static uint32_t level = 0;
  if (node)
  {
    level++;
    iot_node_dump (node->left, "Left");
    level--;
    char * key = iot_data_to_json (node->key);
    for (uint32_t i = level; i > 0; i --) printf ("   ");
    printf ("%s %s Key: %s\n", msg, (node->colour == IOT_NODE_BLACK) ? "Black" : "Red", key);
    free (key);
    level++;
    iot_node_dump (node->right, "Right");
    level--;
  }
}

extern void iot_data_map_dump (iot_data_t * map)
{
  iot_data_map_t * mp = (iot_data_map_t*) map;
  printf ("\nMap size: %" PRIu32 "\n", iot_data_map_size (map));
  iot_node_dump (mp->tree, "Root");
}

static uint32_t iot_node_check (const iot_node_t * node, const iot_node_t * parent)
{
  // Returns black height of subtree, or zero if red/black or parent link invariants violated
  if (node == NULL) return 1u;
  if (node->parent != parent) return 0u;
  if (node->left && iot_data_cmp (node->left->key, node->key, false) >= 0) return 0u;
  if (node->right && iot_data_cmp (node->right->key, node->key, false) <= 0) return 0u;
  if (IS_RED (node) && (IS_RED (node->left) || IS_RED (node->right))) return 0u;
  uint32_t left = iot_node_check (node->left, node);
  uint32_t right = iot_node_check (node->right, node);
  if (left == 0u || left != right) return 0u;
  return left + (IS_BLACK (node) ? 1u : 0u);
}

extern bool iot_data_map_check (const iot_data_t * map)
{
  const iot_data_map_t * mp = (const iot_data_map_t*) map;
  return IS_BLACK (mp->tree) && (iot_node_check (mp->tree, NULL) != 0u);
}

// Check that a container or array hash (whether maintained incrementally or pending) matches a full calculation

extern bool iot_data_hash_check (const iot_data_t * data)
{
  return iot_data_hash (data) == iot_data_hash_calc (data);
}

#endif

uint32_t iot_data_length (const iot_data_t * data)
{
  assert (data && (data->type <= IOT_DATA_MAP));
  uint32_t length = 1;

  switch (data->type)
  {
    case IOT_DATA_VECTOR:
      length = ((const iot_data_vector_t*) data)->size;
      break;
    case IOT_DATA_MAP:
      length = ((const iot_data_map_t*) data)->size;
      break;
    case IOT_DATA_LIST:
    {
      const iot_data_list_t *impl = (const iot_data_list_t *) data;
      length = impl->head ? impl->head->length : 0;
      break;
    }
    case IOT_DATA_BINARY:
    case IOT_DATA_ARRAY:
      length = ((const iot_data_array_t*) data)->length;
      break;
    default:
      break;
  }

  return length;
}

void iot_data_iter (const iot_data_t * data, iot_data_iter_t *iter)
{
  iter->_type = data->type;
  switch (iter->_type)
  {
    case IOT_DATA_VECTOR:
      iot_data_vector_iter (data, &iter->_iter.vector);
      break;
    case IOT_DATA_MAP:
      iot_data_map_iter (data, &iter->_iter.map);
      break;
    case IOT_DATA_LIST:
      iot_data_list_iter (data, &iter->_iter.list);
      break;
    default:
      assert (false);
  }
}

bool iot_data_iter_next (iot_data_iter_t * iter)
{
  switch (iter->_type)
  {case IOT_DATA_VECTOR:
      return iot_data_vector_iter_next (&iter->_iter.vector);
    case IOT_DATA_MAP:
      return iot_data_map_iter_next (&iter->_iter.map);
    case IOT_DATA_LIST:
      return iot_data_list_iter_next ( &iter->_iter.list);
    default:
      assert (false);
      return false;
  }
}

bool iot_data_iter_has_next (const iot_data_iter_t * iter)
{
  switch (iter->_type)
  {
    case IOT_DATA_VECTOR:
      return iot_data_vector_iter_has_next (&iter->_iter.vector);
    case IOT_DATA_MAP:
      return iot_data_map_iter_has_next (&iter->_iter.map);
    case IOT_DATA_LIST:
      return iot_data_list_iter_has_next ( &iter->_iter.list);
    default:
      assert (false);
      return false;
  }
}

bool iot_data_iter_prev (iot_data_iter_t * iter)
{
  switch (iter->_type)
  {
    case IOT_DATA_VECTOR:
      return iot_data_vector_iter_prev (&iter->_iter.vector);
    case IOT_DATA_MAP:
      return iot_data_map_iter_prev (&iter->_iter.map);
    case IOT_DATA_LIST:
      return iot_data_list_iter_prev ( &iter->_iter.list);
    default:
      assert (false);
      return false;
  }
}

const iot_data_t *iot_data_iter_value (const iot_data_iter_t * iter)
{
  switch (iter->_type)
  {
    case IOT_DATA_VECTOR:
      return iot_data_vector_iter_value (&iter->_iter.vector);
    case IOT_DATA_MAP:
      return iot_data_map_iter_value (&iter->_iter.map);
    case IOT_DATA_LIST:
      return iot_data_list_iter_value ( &iter->_iter.list);
    default:
      assert (false);
      return NULL;
  }
}
