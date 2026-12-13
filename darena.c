#include "derp.h"
#include <stddef.h>

#define DARENA_ALIGN 16

void* darena_allocator_alloc(isize len, bool clean, d_alloc_data data) {
  d_arena * arena = (d_arena*)data.ctx;
  void * out = darena_alloc(arena, len);
  if (out && clean) memset(out, 0, len);
  return out;
}

void* darena_allocator_realloc(void * block, isize len, d_alloc_data data) {
  (void) block;
  (void) len;
  (void) data;
  dlog_error("Arena reallocation not implemented yet");
  return NULL;
}

void darena_allocator_free(void* ptr, d_alloc_data data) {
  (void)ptr;
  (void)data;
}

d_allocator darena_make_allocator( d_arena * arena ) {
  return (d_allocator) {
    darena_allocator_alloc,
    darena_allocator_realloc,
    darena_allocator_free,
    (void*)arena
  };
}

d_bucket * dbucket_new(isize size, d_allocator alloc) {
  isize sb = sizeof(d_bucket) + sizeof(isize) * size;

  d_bucket * b = dalloc_alloc(alloc, sb);
  if(!b) { return NULL; }
  b->next = NULL;
  b->size = size;
  b->index = 0;
  return b;
}

d_arena darena_init(isize size, d_allocator alloc) {
  d_arena out = { 0 };
  out.alloc = alloc;
  out.bucket_size = size;
  d_bucket * buck = dbucket_new(size, out.alloc);
  out.root = buck;
  out.cur  = buck;
  out.allocations = 0;
  return out;
}

static isize pad_align(const d_bucket * b) {
  usize p = (usize)&b->data[b->index];
  usize a = (p + DARENA_ALIGN - 1) & ~(uintptr_t)(DARENA_ALIGN - 1);
  return (isize)((a - p) / sizeof(isize));
}

void * darena_calloc (d_arena *buf, isize len) {
  void * out = darena_alloc(buf, len);
  if(!out) return NULL;

  memset(out, 0, len);
  return out;
}

void * darena_alloc (d_arena *buf, isize size) {
  if(size < 0) return NULL;
  isize words = (size + sizeof(isize) - 1) / sizeof(isize);
  isize need = words + DARENA_ALIGN;

  if(buf->cur == NULL) {
    buf->cur = dbucket_new(MAX(buf->bucket_size, need), buf->alloc);
    if(!buf->cur) return NULL;
    if(!buf->root) buf->root = buf->cur;
  }

  while(buf->cur->index + pad_align(buf->cur) + words > buf->cur->size && buf->cur->next != NULL ) {
    buf->cur = buf->cur->next;
  }

  if (buf->cur->index + pad_align(buf->cur) + words > buf->cur->size) {
    d_bucket * nb = dbucket_new(MAX(buf->bucket_size, need), buf->alloc);
    if(!nb) return NULL;
    buf->cur->next = nb;
    buf->cur = nb;
  }

  buf->cur->index += pad_align(buf->cur);
  void *result = &buf->cur->data[buf->cur->index];
  buf->cur->index += words;
  buf->allocations++;

  return result;
}

void darena_clear ( d_arena* buf ) {
  for (d_bucket * b = buf->root; b != NULL; b = b->next ) {
    b->index = 0;
  }
  buf->allocations = 0;
  buf->cur = buf->root;
}

void darena_free (d_arena* buf) {
  d_bucket * b = buf->root;
  while ( b ) {
    d_bucket * next = b->next;
    dalloc_free(buf->alloc, b);
    b = next;
  }

  buf->allocations = 0;
  buf->root = NULL;
  buf->cur = NULL;
}
