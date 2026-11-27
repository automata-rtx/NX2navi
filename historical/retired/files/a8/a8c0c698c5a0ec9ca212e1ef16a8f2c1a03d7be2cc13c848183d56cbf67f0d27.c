#include "rc_native_rmw_word.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv) {
    assert(argc == 3);
    FILE *file = fopen(argv[1], "rb");
    assert(file && !fseek(file, 0, SEEK_END));
    long bytes = ftell(file);
    assert(bytes > 0 && bytes % 4 == 0 && !fseek(file, 0, SEEK_SET));
    size_t words = (size_t)bytes / 4;
    uint32_t *original = malloc((size_t)bytes);
    assert(original && fread(original, 4, words, file) == words && !fclose(file));
    RcNativeRmwWord attestation;
    size_t marked;
    uint32_t *out = rc_native_rmw_word_mark(original, words, 31, &attestation, &marked);
    assert(out && marked > words && attestation.atomic_word == 52141 && attestation.c0_byte == 0x780);
    FILE *dump = fopen(argv[2], "wb");
    assert(dump && fwrite(out, sizeof *out, marked, dump) == marked && !fclose(dump));
    free(out);
    free(original);
    puts("stock native mesh instrumentation generated");
}