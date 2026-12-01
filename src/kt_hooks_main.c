/* kt_hooks_main.c - process entry point for the C11 kt-hooks executable.
 *
 * The hook protocol lives in kt_hooks.c (kt_hooks_main); this wrapper only
 * supplies main() and forwards the exit status.
 */
#include <stdlib.h>

int kt_hooks_main(int argc, char **argv);

int main(int argc, char **argv)
{
    return kt_hooks_main(argc, argv);
}
