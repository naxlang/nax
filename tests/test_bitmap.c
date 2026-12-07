#include "test.h"
#include "utils/bitmap.h"
#include "utils/custom_links.h"
#include "utils/type.h"
#include <stdio.h>

int setup(void **state) {
    return 0;
}

int teardown(void **state) {
    return 0;
}

static void test_bitmap_base() {
    bitmap_t *b = bitmap_new(16);
    assert_int_equal(b->size, 16);
    assert_true(b->bits);

    bitmap_set(b->bits, 7);
    assert_int_equal(bitmap_test(b->bits, 7), 1);
    assert_int_equal(bitmap_set_count(b), 1);

    bitmap_set(b->bits, 11);
    assert_int_equal(bitmap_test(b->bits, 11), 1);
    assert_int_equal(bitmap_set_count(b), 2);

    bitmap_clear(b->bits, 7);
    assert_int_equal(bitmap_test(b->bits, 11), 1);
    assert_int_equal(bitmap_test(b->bits, 7), 0);
    assert_int_equal(bitmap_set_count(b), 1);
    //    printf("hello\n");
}

static void test_bitmap_batch_set() {
    bitmap_t *b = bitmap_new(16);

    // Test batch set within single byte
    bitmap_batch_set(b->bits, 2, 3); // Set bits 2, 3, 4
    assert_int_equal(bitmap_test(b->bits, 2), 1);
    assert_int_equal(bitmap_test(b->bits, 3), 1);
    assert_int_equal(bitmap_test(b->bits, 4), 1);
    assert_int_equal(bitmap_test(b->bits, 1), 0);
    assert_int_equal(bitmap_test(b->bits, 5), 0);
    assert_int_equal(bitmap_set_count(b), 3);

    // Test batch set across multiple bytes
    bitmap_t *b2 = bitmap_new(16);
    bitmap_batch_set(b2->bits, 6, 4); // Set bits 6, 7, 8, 9
    assert_int_equal(bitmap_test(b2->bits, 6), 1);
    assert_int_equal(bitmap_test(b2->bits, 7), 1);
    assert_int_equal(bitmap_test(b2->bits, 8), 1);
    assert_int_equal(bitmap_test(b2->bits, 9), 1);
    assert_int_equal(bitmap_test(b2->bits, 5), 0);
    assert_int_equal(bitmap_test(b2->bits, 10), 0);
    assert_int_equal(bitmap_set_count(b2), 4);

    // Test batch set with count 0
    bitmap_t *b3 = bitmap_new(16);
    bitmap_batch_set(b3->bits, 5, 0);
    assert_int_equal(bitmap_set_count(b3), 0);

    // Test batch set entire byte
    bitmap_t *b4 = bitmap_new(16);
    bitmap_batch_set(b4->bits, 8, 8); // Set entire second byte
    for (int i = 8; i < 16; i++) {
        assert_int_equal(bitmap_test(b4->bits, i), 1);
    }
    for (int i = 0; i < 8; i++) {
        assert_int_equal(bitmap_test(b4->bits, i), 0);
    }
    assert_int_equal(bitmap_set_count(b4), 8);

    bitmap_free(b);
    bitmap_free(b2);
    bitmap_free(b3);
    bitmap_free(b4);
}

static void test_bitmap_batch_clear() {
    bitmap_t *b = bitmap_new(16);

    // First set all bits
    for (int i = 0; i < 16; i++) {
        bitmap_set(b->bits, i);
    }
    assert_int_equal(bitmap_set_count(b), 16);

    // Test batch clear within single byte
    bitmap_batch_clear(b->bits, 2, 3); // Clear bits 2, 3, 4
    assert_int_equal(bitmap_test(b->bits, 0), 1);
    assert_int_equal(bitmap_test(b->bits, 1), 1);
    assert_int_equal(bitmap_test(b->bits, 2), 0);
    assert_int_equal(bitmap_test(b->bits, 3), 0);
    assert_int_equal(bitmap_test(b->bits, 4), 0);
    assert_int_equal(bitmap_test(b->bits, 5), 1);
    assert_int_equal(bitmap_set_count(b), 13);

    // Test batch clear across multiple bytes
    bitmap_batch_clear(b->bits, 6, 4); // Clear bits 6, 7, 8, 9
    assert_int_equal(bitmap_test(b->bits, 0), 1);
    assert_int_equal(bitmap_test(b->bits, 1), 1);
    assert_int_equal(bitmap_test(b->bits, 2), 0);
    assert_int_equal(bitmap_test(b->bits, 3), 0);
    assert_int_equal(bitmap_test(b->bits, 4), 0);
    assert_int_equal(bitmap_test(b->bits, 5), 1);
    assert_int_equal(bitmap_test(b->bits, 6), 0);
    assert_int_equal(bitmap_test(b->bits, 7), 0);
    assert_int_equal(bitmap_test(b->bits, 8), 0);
    assert_int_equal(bitmap_test(b->bits, 9), 0);
    assert_int_equal(bitmap_test(b->bits, 5), 1);
    assert_int_equal(bitmap_test(b->bits, 10), 1);
    assert_int_equal(bitmap_set_count(b), 9);

    // Test batch clear with count 0
    int count_before = bitmap_set_count(b);
    bitmap_batch_clear(b->bits, 10, 0);
    assert_int_equal(bitmap_set_count(b), count_before);

    // Test batch clear remaining bits
    bitmap_batch_clear(b->bits, 0, 16); // Clear all bits
    for (int i = 0; i < 16; i++) {
        assert_int_equal(bitmap_test(b->bits, i), 0);
    }
    assert_int_equal(bitmap_set_count(b), 0);

    bitmap_free(b);
}

static void test_bitmap_batch_operations_combined() {
    bitmap_t *b = bitmap_new(16);

    // Set some bits using batch_set
    bitmap_batch_set(b->bits, 0, 8); // Set first byte
    bitmap_batch_set(b->bits, 12, 4); // Set bits 12-15 (still within size range)
    assert_int_equal(bitmap_set_count(b), 12);

    // Clear some bits using batch_clear
    bitmap_batch_clear(b->bits, 2, 4); // Clear bits 2-5
    assert_int_equal(bitmap_set_count(b), 8);

    // Verify specific bits
    assert_int_equal(bitmap_test(b->bits, 0), 1);
    assert_int_equal(bitmap_test(b->bits, 1), 1);
    assert_int_equal(bitmap_test(b->bits, 2), 0);
    assert_int_equal(bitmap_test(b->bits, 3), 0);
    assert_int_equal(bitmap_test(b->bits, 4), 0);
    assert_int_equal(bitmap_test(b->bits, 5), 0);
    assert_int_equal(bitmap_test(b->bits, 6), 1);
    assert_int_equal(bitmap_test(b->bits, 7), 1);
    assert_int_equal(bitmap_test(b->bits, 12), 1);
    assert_int_equal(bitmap_test(b->bits, 13), 1);
    assert_int_equal(bitmap_test(b->bits, 14), 1);
    assert_int_equal(bitmap_test(b->bits, 15), 1);

    bitmap_free(b);
}

static void test_bitmap_grow_exact_byte_boundary() {
    bitmap_t *b = bitmap_new(16);

    // Bit 128 is the first bit after a 16-byte bitmap. Growing must happen
    // when index / 8 equals the current byte capacity.
    bitmap_grow_set(b, 16 * 8, true);
    assert_true(b->size > 16);
    assert_int_equal(bitmap_test(b->bits, 16 * 8), 1);

    bitmap_free(b);
}

static void test_bitmap_grow_to_preserves_bits() {
    bitmap_t *b = bitmap_new(1);
    bitmap_set(b->bits, 0);

    bitmap_grow_to(b, 2);

    assert_true(b->size >= 2);
    assert_true(bitmap_test(b->bits, 0));
    assert_true(!bitmap_test(b->bits, 8));
    bitmap_free(b);
}

static void test_gc_bits_size_is_in_bytes() {
    // 104800-byte native frame: 13100 pointer slots, 1638 bitmap bytes.
    assert_int_equal(calc_gc_bits_size(104800, 8), 1638);

    // Rounding is still in pointer slots, then converted to bytes.
    assert_int_equal(calc_gc_bits_size(0, 8), 0);
    assert_int_equal(calc_gc_bits_size(1, 8), 1);
    assert_int_equal(calc_gc_bits_size(8, 8), 1);
    assert_int_equal(calc_gc_bits_size(9, 8), 1);
    assert_int_equal(calc_gc_bits_size(64, 8), 1);
    assert_int_equal(calc_gc_bits_size(65, 8), 2);
    assert_int_equal(calc_gc_bits_size(32, 4), 1);
    assert_int_equal(calc_gc_bits_size(33, 4), 2);
}

static void test_data_put_aligns_records() {
    uint8_t byte = 0xA5;
    uint64_t byte_offset = data_put(&byte, sizeof(byte));
    assert_int_equal(byte_offset % POINTER_SIZE, 0);

    // Mark the unused storage to check that data_put clears the padding.
    memset(CTDATA(byte_offset + 1), 0xA5, POINTER_SIZE - 1);
    uint64_t word = 42;
    uint64_t word_offset = data_put((uint8_t *) &word, sizeof(word));

    assert_int_equal(word_offset, byte_offset + POINTER_SIZE);
    assert_int_equal(*CTDATA(byte_offset), byte);
    assert_int_equal(*(uint64_t *) CTDATA(word_offset), word);
    for (uint64_t i = byte_offset + 1; i < word_offset; ++i) {
        assert_int_equal(*CTDATA(i), 0);
    }
}

int main(void) {
    test_bitmap_base();
    test_bitmap_batch_set();
    test_bitmap_batch_clear();
    test_bitmap_batch_operations_combined();
    test_bitmap_grow_exact_byte_boundary();
    test_bitmap_grow_to_preserves_bits();
    test_gc_bits_size_is_in_bytes();
    test_data_put_aligns_records();
    printf("All bitmap batch tests passed!\n");
}
