/* Writes the decoded DX7 bank (128 x 128 bytes) to the file named in argv[1].
 * The source under test is included, so both language builds run as shipped. */
#include <stdio.h>
#include "../app/fm_factory.c"
void groove_fm_unpack(uint8_t patch[156], const uint8_t vmem[128]) { (void)patch; (void)vmem; }
int main(int argc, char **argv)
{
    FILE *f = argc > 1 ? fopen(argv[1], "wb") : NULL;
    if (!f) return 1;
    for (unsigned i = 0; i < FM1_FM_PROGRAMS; ++i)
        if (fwrite(groove_fm_factory_raw(i), 1, 128, f) != 128) return 1;
    return fclose(f) != 0;
}
