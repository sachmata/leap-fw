/* Unit test for fx3flash's jump-result handling; built by tests/test_fx3flash_cli.py. */
#define main fx3flash_main
#include "../../tools/fx3flash.c"
#undef main

static int fails;
#define CHECK(expr, want) do { int got = (expr); if (got != (want)) { \
    printf("FAIL %s: got %d want %d\n", #expr, got, (want)); fails++; } } while (0)

int main(void)
{
    /* RAM loader ACKs a valid jump; a STALL means it refused the entry. */
    CHECK(classify_jump(0, 1), JUMP_ACKED);
    CHECK(classify_jump(LIBUSB_ERROR_PIPE, 1), JUMP_REFUSED);
    CHECK(classify_jump(LIBUSB_ERROR_NO_DEVICE, 1), JUMP_UNCERTAIN);
    CHECK(classify_jump(LIBUSB_ERROR_IO, 1), JUMP_UNCERTAIN);
    CHECK(classify_jump(LIBUSB_ERROR_TIMEOUT, 1), JUMP_UNCERTAIN);
    /* ROM loader may disconnect before the status stage: PIPE/NO_DEVICE are normal there. */
    CHECK(classify_jump(0, 0), JUMP_ACKED);
    CHECK(classify_jump(LIBUSB_ERROR_PIPE, 0), JUMP_ACKED);
    CHECK(classify_jump(LIBUSB_ERROR_NO_DEVICE, 0), JUMP_ACKED);
    CHECK(classify_jump(LIBUSB_ERROR_IO, 0), JUMP_UNCERTAIN);
    if (fails) { printf("%d failure(s)\n", fails); return 1; }
    printf("fx3flash jump: all checks passed\n");
    return 0;
}
