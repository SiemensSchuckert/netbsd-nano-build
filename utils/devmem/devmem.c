/*
 * Linux-style devmem tool.
 * Before use:
 * change securelevel to be less than 1 and load module: ./load.sh
 */

#include <sys/types.h>
#include <sys/mman.h>

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage:\n"
        "  %s ADDRESS {8|16|32|64}\n"
        "  %s ADDRESS {8|16|32|64} VALUE\n",
        prog, prog);
    exit(EXIT_FAILURE);
}

static uint64_t parse_value(const char *s)
{
    char *end;
    errno = 0;

    uint64_t v = strtoull(s, &end, 0);

    /* strtoull() silently wraps negative numbers, so reject '-' */
    if (errno || *s == '\0' || *end != '\0' || strchr(s, '-') != NULL) {
        fprintf(stderr, "Invalid value: %s\n", s);
        exit(EXIT_FAILURE);
    }

    return v;
}

int main(int argc, char **argv)
{
    if (argc != 3 && argc != 4)
        usage(argv[0]);

    int writing = (argc == 4);
    uint64_t address = parse_value(argv[1]);
    uint64_t width = parse_value(argv[2]);
    uint64_t value = 0;

    if (width != 8 && width != 16 && width != 32 && width != 64)
        usage(argv[0]);

    /* Check the value before touching the hardware. */
    if (writing) {
        value = parse_value(argv[3]);
        if (width != 64 && value >= (UINT64_C(1) << width)) {
            fprintf(stderr, "Value does not fit in %" PRIu64 " bits\n", width);
            return EXIT_FAILURE;
        }
    }

    size_t size = (size_t)(width / 8);

    if (address % size != 0) {
        fprintf(stderr, "Unaligned address\n");
        return EXIT_FAILURE;
    }

    if (address > (uint64_t)INT64_MAX - (size - 1)) {
        fprintf(stderr, "Address out of range\n");
        return EXIT_FAILURE;
    }

    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) {
        perror("sysconf");
        return EXIT_FAILURE;
    }

    uint64_t page_mask = (uint64_t)page_size - 1;
    uint64_t base = address & ~page_mask;
    size_t offset = (size_t)(address - base);
    /* An aligned access never crosses a page. */
    size_t map_size = (size_t)page_size;

    int fd = open("/dev/mem", writing ? O_RDWR : O_RDONLY);
    if (fd < 0) {
        perror("open /dev/mem");
        return EXIT_FAILURE;
    }

    fprintf(stderr, "Address 0x%" PRIx64 ", base 0x%" PRIx64
        ", offset 0x%zx, page size %ld\n",
        address, base, offset, page_size);

    void *map = mmap(NULL, map_size,
        writing ? PROT_READ | PROT_WRITE : PROT_READ,
        MAP_SHARED, fd, (off_t)base);

    if (map == MAP_FAILED) {
        perror("mmap");
        close(fd);
        return EXIT_FAILURE;
    }

    /* If the board hangs after this line, the access itself caused it. */
    fprintf(stderr, "Mapped, %s now\n", writing ? "writing" : "reading");

    volatile void *ptr = (volatile char *)map + offset;

    if (writing) {
        /* Write only: no read first, reads can have side effects. */
        if (width == 8)
            *(volatile uint8_t *)ptr = (uint8_t)value;
        else if (width == 16)
            *(volatile uint16_t *)ptr = (uint16_t)value;
        else if (width == 32)
            *(volatile uint32_t *)ptr = (uint32_t)value;
        else
            *(volatile uint64_t *)ptr = value;

        fprintf(stderr, "Wrote 0x%" PRIx64 " to 0x%" PRIx64 "\n",
            value, address);
    } else {
        if (width == 8)
            value = *(volatile uint8_t *)ptr;
        else if (width == 16)
            value = *(volatile uint16_t *)ptr;
        else if (width == 32)
            value = *(volatile uint32_t *)ptr;
        else
            value = *(volatile uint64_t *)ptr;

        printf("0x%0*" PRIx64 "\n", (int)(width / 4), value);
    }

    munmap(map, map_size);
    close(fd);

    return EXIT_SUCCESS;
}