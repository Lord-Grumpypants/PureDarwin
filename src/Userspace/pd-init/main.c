#include "runtime.h"

static char *launchd_argv[] = { "/sbin/launchd", 0 };
static char *empty_env[] = { 0 };

__attribute__((noreturn))
void pd_init_main(long *initial_stack)
{
    (void)initial_stack;
    pd_sys_execve(launchd_argv[0],launchd_argv,empty_env);
    static const char error[]="pd-init: exec /sbin/launchd failed\\n";
    pd_sys_write(2,error,sizeof(error)-1);
    pd_exit_forever();
}
