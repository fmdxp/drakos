#include "stdio.h"
#include "unistd.h"

int main() {
    puts("DEPENDENT_SERVICE_EXECUTED");
    for (;;) sleep(1);
}
