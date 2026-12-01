/* kt_mcp_main.c - process entry point for the C11 kt-mcp executable.
 *
 * The stdio JSON-RPC server lives in kt_mcp.c (kt_mcp_main); this wrapper only
 * supplies main() and forwards the exit status, mirroring kt_main.c and
 * kt_hooks_main.c so the server logic stays callable without a process
 * boundary.
 */
#include <stdlib.h>

int kt_mcp_main(int argc, char **argv);

int main(int argc, char **argv)
{
    return kt_mcp_main(argc, argv);
}
