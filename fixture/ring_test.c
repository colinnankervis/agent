#include "lisp_plane.h"

#include <stdio.h>
#include <string.h>

int main(void) {
    struct plane_msg think;

    if (sizeof(struct plane_msg) != 160) {
        fprintf(stderr, "ring-test: plane_msg is %zu bytes\n", sizeof(struct plane_msg));
        return 1;
    }
    memset(&think, 0, sizeof think);
    think.op = PLANE_OP_THINK;
    if (think.name[0] != '\0' || think.key[0] != '\0' || think.caste[0] != '\0' ||
        think.flags != 0) {
        fprintf(stderr, "ring-test: THINK name is not empty\n");
        return 1;
    }
    if (plane_ring_self_test() != 0) {
        fprintf(stderr, "ring-test: SPSC check failed\n");
        return 1;
    }
    printf("ring-test ok\n");
    return 0;
}
