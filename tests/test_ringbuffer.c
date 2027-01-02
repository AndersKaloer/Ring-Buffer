#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../ringbuffer.h"

#define CHECK(cond)                                                          \
  do {                                                                       \
    if(!(cond)) {                                                            \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
      exit(1);                                                               \
    }                                                                        \
  } while(0)

/*
 * Regression tests for ring_buffer_queue_arr and ring_buffer_dequeue_arr.
 * Verifies exact byte-for-byte backing array, head/tail index, and return value
 * equivalence against a simple modulo reference implementation across:
 *   - zero-length transfers with NULL data pointers
 *   - buf_size == 1 (mask == 0) through buf_size == 1024
 *   - transfers below, at, and above the 16-byte memcpy threshold (1..36+ bytes)
 *   - single-segment (non-wrapping) and two-segment (wrapping) copies
 *   - exact fill, partial overwrite, size == buf_size, and size > buf_size
 *   - canary guard bytes surrounding both backing and destination buffers
 *   - deterministic mixed-API fuzz sequences
 */

typedef struct {
  char *buf;
  size_t cap;
  size_t head;
  size_t tail;
} ref_ring_t;

static void ref_init(ref_ring_t *r, char *buf, size_t cap) {
  r->buf = buf;
  r->cap = cap;
  r->head = 0;
  r->tail = 0;
}

static size_t ref_num_items(const ref_ring_t *r) {
  if(r->head >= r->tail) {
    return r->head - r->tail;
  }
  return r->cap - r->tail + r->head;
}

static void ref_queue(ref_ring_t *r, char data) {
  if(ref_num_items(r) == (r->cap - 1)) {
    r->tail = (r->tail + 1) % r->cap;
  }
  r->buf[r->head] = data;
  r->head = (r->head + 1) % r->cap;
}

static void ref_queue_arr(ref_ring_t *r, const char *data, size_t size) {
  size_t i;
  for(i = 0; i < size; i++) {
    ref_queue(r, data[i]);
  }
}

static uint8_t ref_dequeue(ref_ring_t *r, char *data) {
  if(r->head == r->tail) {
    return 0;
  }
  *data = r->buf[r->tail];
  r->tail = (r->tail + 1) % r->cap;
  return 1;
}

static size_t ref_dequeue_arr(ref_ring_t *r, char *data, size_t len) {
  size_t cnt = 0;
  while((cnt < len) && ref_dequeue(r, &data[cnt])) {
    cnt++;
  }
  return cnt;
}

static uint32_t next_u32(uint32_t *state) {
  uint32_t x = *state;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  *state = x;
  return x;
}

static void assert_canaries(const char *mem, size_t guard, size_t len) {
  size_t g;
  for(g = 0; g < guard; g++) {
    CHECK((unsigned char)mem[g] == 0xA5);
    CHECK((unsigned char)mem[guard + len + g] == 0x5A);
  }
}

static void assert_state_eq(ring_buffer_t *rb, const ref_ring_t *ref,
                            const char *rb_mem, size_t guard, size_t cap) {
  assert_canaries(rb_mem, guard, cap);
  CHECK(rb->head_index == ref->head);
  CHECK(rb->tail_index == ref->tail);
  CHECK(memcmp(rb->buffer, ref->buf, cap) == 0);
  CHECK(ring_buffer_num_items(rb) == ref_num_items(ref));
  CHECK(ring_buffer_is_empty(rb) == (ref->head == ref->tail));
  CHECK(ring_buffer_is_full(rb) == (ref_num_items(ref) == (cap - 1)));
}

static void test_exhaustive_small_and_threshold(void) {
  const size_t guard = 16;
  const size_t caps[] = {1, 2, 4, 8, 16, 32};
  char src[96];
  size_t i;
  for(i = 0; i < sizeof(src); i++) {
    src[i] = (char)(0x20 + ((i * 41) % 95));
  }

  size_t ci;
  for(ci = 0; ci < sizeof(caps) / sizeof(caps[0]); ci++) {
    size_t cap = caps[ci];
    char rb_mem[16 + 32 + 16];
    char ref_mem[32];
    char out_rb[16 + 96 + 16];
    char out_ref[96];
    size_t step = (cap <= 16) ? 1 : 3;
    size_t tail, head, n;

    for(tail = 0; tail < cap; tail += step) {
      for(head = 0; head < cap; head += step) {
        size_t max_n = cap * 2 + 8;
        if(max_n > sizeof(src)) {
          max_n = sizeof(src);
        }
        for(n = 0; n <= max_n; n++) {
          ring_buffer_t rb;
          ref_ring_t ref;

          /* Test ring_buffer_queue_arr (including NULL when n == 0) */
          memset(rb_mem, 0xA5, guard);
          memset(rb_mem + guard, 0x33, cap);
          memset(rb_mem + guard + cap, 0x5A, guard);
          memset(ref_mem, 0x33, cap);
          ring_buffer_init(&rb, rb_mem + guard, cap);
          ref_init(&ref, ref_mem, cap);
          rb.tail_index = tail;
          rb.head_index = head;
          ref.tail = tail;
          ref.head = head;

          ring_buffer_queue_arr(&rb, (n == 0) ? NULL : src, n);
          ref_queue_arr(&ref, (n == 0) ? NULL : src, n);
          assert_state_eq(&rb, &ref, rb_mem, guard, cap);

          /* Test ring_buffer_dequeue_arr (including NULL when n == 0) */
          memset(rb_mem, 0xA5, guard);
          for(i = 0; i < cap; i++) {
            rb_mem[guard + i] = (char)(0x40 + i);
            ref_mem[i] = (char)(0x40 + i);
          }
          memset(rb_mem + guard + cap, 0x5A, guard);
          ring_buffer_init(&rb, rb_mem + guard, cap);
          ref_init(&ref, ref_mem, cap);
          rb.tail_index = tail;
          rb.head_index = head;
          ref.tail = tail;
          ref.head = head;

          memset(out_rb, 0xA5, guard);
          memset(out_rb + guard, 0xCC, max_n);
          memset(out_rb + guard + max_n, 0x5A, guard);
          memset(out_ref, 0xCC, max_n);

          ring_buffer_size_t got = ring_buffer_dequeue_arr(&rb, (n == 0) ? NULL : (out_rb + guard), n);
          size_t exp = ref_dequeue_arr(&ref, (n == 0) ? NULL : out_ref, n);
          CHECK(got == exp);
          assert_canaries(out_rb, guard, max_n);
          CHECK(memcmp(out_rb + guard, out_ref, max_n) == 0);
          assert_state_eq(&rb, &ref, rb_mem, guard, cap);
        }
      }
    }
  }
}

static void test_threshold_boundaries(void) {
  /* Explicit coverage of sizes 0, 1, 15, 16, 17, wrap, non-wrap, and overfill */
  const size_t guard = 16;
  const size_t cap = 64;
  const size_t sizes[] = {0, 1, 2, 7, 15, 16, 17, 31, 32, 63, 64, 65, 128, 145};
  const size_t starts[] = {0, 1, 15, 16, 48, 55, 62, 63};
  char src[200];
  size_t i;
  for(i = 0; i < sizeof(src); i++) {
    src[i] = (char)(i * 7 + 3);
  }

  size_t si, ti;
  for(ti = 0; ti < sizeof(starts) / sizeof(starts[0]); ti++) {
    for(si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
      char rb_mem[16 + 64 + 16];
      char ref_mem[64];
      char out_rb[16 + 200 + 16];
      char out_ref[200];
      ring_buffer_t rb;
      ref_ring_t ref;

      memset(rb_mem, 0xA5, guard);
      memset(rb_mem + guard, 0x11, cap);
      memset(rb_mem + guard + cap, 0x5A, guard);
      memset(ref_mem, 0x11, cap);
      ring_buffer_init(&rb, rb_mem + guard, cap);
      ref_init(&ref, ref_mem, cap);
      rb.tail_index = starts[ti];
      rb.head_index = (starts[ti] + 10) & (cap - 1);
      ref.tail = rb.tail_index;
      ref.head = rb.head_index;

      size_t sz = sizes[si];
      ring_buffer_queue_arr(&rb, (sz == 0) ? NULL : src, sz);
      ref_queue_arr(&ref, (sz == 0) ? NULL : src, sz);
      assert_state_eq(&rb, &ref, rb_mem, guard, cap);

      memset(out_rb, 0xA5, guard);
      memset(out_rb + guard, 0xEE, sizeof(out_ref));
      memset(out_rb + guard + sizeof(out_ref), 0x5A, guard);
      memset(out_ref, 0xEE, sizeof(out_ref));

      ring_buffer_size_t got = ring_buffer_dequeue_arr(&rb, (sz == 0) ? NULL : (out_rb + guard), sz);
      size_t exp = ref_dequeue_arr(&ref, (sz == 0) ? NULL : out_ref, sz);
      CHECK(got == exp);
      assert_canaries(out_rb, guard, sizeof(out_ref));
      CHECK(memcmp(out_rb + guard, out_ref, sizeof(out_ref)) == 0);
      assert_state_eq(&rb, &ref, rb_mem, guard, cap);
    }
  }
}

static void test_fuzz_large_buffers(void) {
  const size_t guard = 16;
  const size_t caps[] = {64, 256, 1024};
  uint32_t rng = 0xCAFEBABEu;
  char src[2400];
  char out_rb[16 + 2400 + 16];
  char out_ref[2400];
  size_t i, ci;
  for(i = 0; i < sizeof(src); i++) {
    src[i] = (char)(next_u32(&rng) & 0xFFu);
  }

  for(ci = 0; ci < sizeof(caps) / sizeof(caps[0]); ci++) {
    size_t cap = caps[ci];
    char *rb_mem = (char *)malloc(cap + 2 * guard);
    char *ref_mem = (char *)malloc(cap);
    CHECK(rb_mem != NULL && ref_mem != NULL);
    memset(rb_mem, 0xA5, guard);
    memset(rb_mem + guard, 0x22, cap);
    memset(rb_mem + guard + cap, 0x5A, guard);
    memset(ref_mem, 0x22, cap);

    ring_buffer_t rb;
    ref_ring_t ref;
    ring_buffer_init(&rb, rb_mem + guard, cap);
    ref_init(&ref, ref_mem, cap);

    int step;
    for(step = 0; step < 5000; step++) {
      uint32_t r = next_u32(&rng);
      uint32_t op = r % 5;
      if(op == 0) {
        char b = (char)(r >> 8);
        ring_buffer_queue(&rb, b);
        ref_queue(&ref, b);
      } else if(op == 1) {
        char a = 0x77, b = 0x77;
        CHECK(ring_buffer_dequeue(&rb, &a) == ref_dequeue(&ref, &b));
        CHECK(a == b);
      } else if(op == 2 || op == 3) {
        size_t n = (op == 2) ? (size_t)(next_u32(&rng) % 24u)
                             : (size_t)(next_u32(&rng) % (cap * 2 + 19));
        size_t off = (size_t)(next_u32(&rng) % (sizeof(src) - n));
        ring_buffer_queue_arr(&rb, (n == 0) ? NULL : (src + off), n);
        ref_queue_arr(&ref, (n == 0) ? NULL : (src + off), n);
      } else {
        size_t n = (size_t)(next_u32(&rng) % (cap + 24));
        memset(out_rb, 0xA5, guard);
        memset(out_rb + guard, 0xDD, n);
        memset(out_rb + guard + n, 0x5A, guard);
        memset(out_ref, 0xDD, n);
        ring_buffer_size_t got = ring_buffer_dequeue_arr(&rb, (n == 0) ? NULL : (out_rb + guard), n);
        size_t exp = ref_dequeue_arr(&ref, (n == 0) ? NULL : out_ref, n);
        CHECK(got == exp);
        assert_canaries(out_rb, guard, n);
        CHECK(memcmp(out_rb + guard, out_ref, n) == 0);
      }
      assert_state_eq(&rb, &ref, rb_mem, guard, cap);
    }

    free(rb_mem);
    free(ref_mem);
  }
}

int main(void) {
  test_exhaustive_small_and_threshold();
  test_threshold_boundaries();
  test_fuzz_large_buffers();
  printf("PASS: test_ringbuffer\n");
  return 0;
}
