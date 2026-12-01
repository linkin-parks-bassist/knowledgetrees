/* kt_main.c - process entry point for the C11 kt executable.
 *
 * All argument parsing and dispatch lives in kt_cli.c so that the same code
 * can be exercised without a process boundary.  This wrapper only forwards
 * argv and returns the command's exit status.
 */
#include <stdlib.h>

int kt_cli_main(int argc, char **argv);

int main(int argc, char **argv)
{
    return kt_cli_main(argc, argv);
}
