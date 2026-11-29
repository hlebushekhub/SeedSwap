#include "stage.h"

#include <stdio.h>
#include <string.h>

static int expect(const char *name, const uint8_t *src, size_t src_n,
                  const uint8_t *want, size_t want_n, bool expected_ok) {
    uint8_t out[64] = {0};
    bool ok = stage_lz4_block(src, src_n, out, want_n);
    if (ok != expected_ok || (ok && memcmp(out, want, want_n))) {
        fprintf(stderr, "FAIL: %s\n", name);
        return 1;
    }
    return 0;
}

int main(void) {
    int failed = 0;
    static const uint8_t literal[] = {0x30, 'a', 'b', 'c'};
    static const uint8_t abc[] = "abc";
    static const uint8_t repeated[] = {0x32, 'a', 'b', 'c', 0x03, 0x00};
    static const uint8_t abcabcabc[] = "abcabcabc";
    static const uint8_t long_match[] = {0x1f, 'x', 0x01, 0x00, 0x02};
    static const uint8_t twenty_two_x[] = "xxxxxxxxxxxxxxxxxxxxxx";
    static const uint8_t long_literal[] = {
        0xf0, 0x02, '0','1','2','3','4','5','6','7','8','9','A','B','C','D','E','F','G'
    };
    static const uint8_t seventeen[] = "0123456789ABCDEFG";
    static const uint8_t bad_zero_offset[] = {0x10, 'x', 0x00, 0x00};
    static const uint8_t bad_far_offset[] = {0x10, 'x', 0x02, 0x00};
    static const uint8_t truncated_literal[] = {0x30, 'a'};
    static const uint8_t missing_extension[] = {0xf0};

    failed += expect("literal-only block", literal, sizeof(literal), abc, 3, true);
    failed += expect("overlapping back-reference", repeated, sizeof(repeated), abcabcabc, 9, true);
    failed += expect("extended match length", long_match, sizeof(long_match), twenty_two_x, 22, true);
    failed += expect("extended literal length", long_literal, sizeof(long_literal), seventeen, 17, true);
    failed += expect("zero back-reference offset", bad_zero_offset, sizeof(bad_zero_offset), NULL, 5, false);
    failed += expect("back-reference before output", bad_far_offset, sizeof(bad_far_offset), NULL, 5, false);
    failed += expect("truncated literal", truncated_literal, sizeof(truncated_literal), NULL, 3, false);
    failed += expect("truncated length extension", missing_extension, sizeof(missing_extension), NULL, 15, false);
    failed += expect("wrong output size", literal, sizeof(literal), NULL, 4, false);

    if (failed) return 1;
    puts("packed LZ4 decoder: literals, overlap, extended lengths and malformed blocks passed");
    return 0;
}
