/*
 * bigelf -- a test program whose loaded data lies far beyond 256 KiB into the
 * file (ROADMAP3 Open Gaps, gap 7: the ELF loader used to slurp at most 256 KiB).
 *
 * 300 KiB of non-zero filler, then a marker word, then more filler.  The exit
 * code says whether the loader brought the marker in correctly: 0 = yes.
 */
#include <stdio.h>

extern const unsigned bigelf_marker[];
extern const unsigned char bigelf_tail[];

__asm__(
    ".data\n"
    ".balign 4\n"
    ".fill 307200, 1, 0x5A\n"
    ".globl bigelf_marker\n"
    "bigelf_marker: .long 0xC0FFEE42\n"
    ".globl bigelf_tail\n"
    "bigelf_tail: .fill 9000, 1, 0xA5\n"
    ".text\n");

int main(void)
{
    int ok = bigelf_marker[0] == 0xC0FFEE42u && bigelf_tail[0] == 0xA5 &&
             bigelf_tail[8999] == 0xA5;
    printf("BIGELF: %s\r\n", ok ? "ok" : "WRONG DATA");
    return ok ? 0 : 1;
}
