/* Command-line entry point for the loader. The same entry is called by the .app front end. */
#include "runtime.h"

int main(int argc, char **argv) {
    return hades_loader_main(argc, argv);
}
