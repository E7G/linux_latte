#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the actual candidate TZ00 poll selection with controlled ACPI outcomes."""
import argparse
import subprocess
import tempfile
from pathlib import Path
p=argparse.ArgumentParser()
p.add_argument("source",type=Path)
data=p.parse_args().source.read_text()
name="static int acpi_thermal_get_polling_frequency("
start=data.index(name)
function=data[start:data.index("\n}",start)+2]
define=next(x for x in data.splitlines() if x.startswith("#define MIPAD2_TZ00_POLL_DECISECONDS"))
mock=r"""
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#include <stddef.h>
#include <string.h>
typedef int acpi_status;
enum { AE_OK, AE_NOT_FOUND, AE_TYPE, AE_ERROR };
#define ACPI_FAILURE(status) ((status) != AE_OK)
#define acpi_handle_debug(...) do { } while (0)
struct acpi_device { void *handle; };
struct acpi_thermal {
    struct acpi_device *device;
    unsigned long temp_dk, polling_frequency;
    bool mipad2_tz00;
};
static int status, returned, calls, readiness, readiness_calls;
static int acpi_thermal_mipad2_aml_ready(void)
{
    ++readiness_calls;
    return readiness;
}
static acpi_status acpi_evaluate_integer(void *handle, const char *name, void *arg,
                                        unsigned long long *result)
{
    assert(handle && !arg && !strcmp(name, "_TZP"));
    ++calls;
    if (status == AE_OK)
        *result = returned;
    return status;
}
"""
test=r"""
int main(void)
{
    unsigned count = 0;
    for (status = AE_OK; status <= AE_ERROR; status++)
    for (returned = 0; returned <= 300; returned += 30)
    for (int critical = 0; critical <= 1; critical++)
    for (int board_zone = 0; board_zone <= 1; board_zone++)
    for (int sentinel = 0; sentinel <= 1; sentinel++)
    for (readiness = -1; readiness <= 1; readiness++) {
        struct acpi_device dev = {.handle = &dev};
        struct acpi_thermal tz = {.device = &dev, .temp_dk = sentinel ? 2732 : 2975,
                                  .polling_frequency = 100, .mipad2_tz00 = board_zone};
        int applicable = status == AE_NOT_FOUND && critical && board_zone && sentinel;
        calls = readiness_calls = 0;
        int rc = acpi_thermal_get_polling_frequency(&tz, critical);
        assert(calls == 1 && readiness_calls == applicable);
        assert(tz.temp_dk == (sentinel ? 2732UL : 2975UL));
        if (status == AE_OK) {
            assert(rc == 0 && tz.polling_frequency == (unsigned long)returned);
        } else if (applicable && readiness == 0) {
            assert(rc == 0 && tz.polling_frequency == 20);
        } else {
            assert(rc == -ENODEV && tz.polling_frequency == 100);
        }
        count++;
    }
    assert(count == 1056);
    assert(acpi_thermal_get_polling_frequency(NULL, true) == -EINVAL);
    return 0;
}
"""
with tempfile.TemporaryDirectory() as d:
    root=Path(d)
    c=root/"poll.c"
    c.write_text(mock+define+"\n"+function+test)
    for opt in ("-O0","-O2"):
        exe=root/"poll"
        subprocess.run(["cc",opt,"-Wall","-Wextra","-Werror","-fsanitize=undefined",c,"-o",exe],check=True)
        subprocess.run([exe],check=True)
print("PASS: 1056 production polling selection cases per build, O0/O2 with UBSan")
