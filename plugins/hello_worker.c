/* Build with: ./forge plugin build plugins/hello_worker.c
   The smallest worker: it talks JSON-lines protocol 3 over stdin/stdout. */
#include <stdio.h>
#include <string.h>

int main(void) {
    char event[8192];
    while (fgets(event, sizeof(event), stdin)) {
        if (strstr(event, "\"event\":\"save\"")) {
            puts("{\"protocol\":3,\"action\":\"notify\",\"message\":\"C worker saw a save\"}");
            fflush(stdout);
        }
    }
    return 0;
}
