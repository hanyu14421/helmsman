/*
 * The help text, kept out of main.c: it is the one part of the program a
 * reader looks at once and a compiler cannot check, and it has nothing to do
 * with parsing arguments or starting units.
 */
#include "helmsman/compat.h"

#include <stdio.h>

#include "internal.h"

void hs_main_usage(FILE *out)
{
    (void)fprintf(out,
        "usage: helmsman [options]\n"
        "\n"
        "options:\n"
        "  --log-level=err|warn|notice|info|debug  console verbosity (default: info)\n"
        "  --allow-non-pid1                        run outside PID 1 (development only)\n"
        "  --fstab=PATH                            generate .mount units from PATH\n"
        "  --console=PATH                          what RunAsConsole= hands out "
        "(default /dev/console)\n"
        "  --unit=FILE                             load a unit; may repeat (development only)\n"
        "  --unit-dir=DIR                          load every unit in DIR, honouring mask and\n"
        "                                          enable links; may repeat\n"
        "  --once                                  exit once startup has settled\n"
        "  --early-boot                            run the S0..S4 stage machine, then continue\n"
        "  --root=PATH                             treat PATH as / for --early-boot (testing)\n"
        "  --control=PATH                          serve the control socket at PATH\n"
        "  --runtime-dir=DIR                       root for RuntimeDirectory= (default /run)\n"
        "  --state-dir=DIR                         root for StateDirectory= (default /var/lib)\n"
        "  --cache-dir=DIR                         root for CacheDirectory= (default /var/cache)\n"
        "  --log-dir=DIR                           root for LogsDirectory= (default /var/log)\n"
        "  --notify-dir=DIR                        where $NOTIFY_SOCKET lives (default /run/helmsman/notify)\n"
        "  --test-clock=FILE                       take the wall clock from FILE (tests)\n"
        "  --version                               print version and exit\n"
        "  --help                                  print this text and exit\n");
}
