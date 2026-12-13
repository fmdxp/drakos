#include "stdio.h"
#include "unistd.h"

int main() {
    puts("base service running");
    for (;;) sleep(1);
}
