#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compile the actual TZ00 selection and thermal dispatch with controlled inputs."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

cli = argparse.ArgumentParser(description=__doc__)
cli.add_argument("--source", type=Path,
                 default=Path(__file__).resolve().parents[2] / "drivers/acpi/thermal.c")
source = cli.parse_args().source.read_text()
names = (
    "static int acpi_thermal_get_temperature(",
    "static bool acpi_thermal_mipad2_tz00(",
    "static int acpi_thermal_mipad2_aml_ready(", 
    "static void acpi_thermal_mipad2_get_temp(",
    "static int thermal_get_temp(",
)
def function(name):
    start = source.index(name)
    return source[start:source.index("\n}", start) + 2]

mock = r"""
#include <errno.h>
#include <limits.h>
#include <assert.h>
#include <stdbool.h>
#include <string.h>
typedef void *acpi_handle;
typedef int acpi_status;
struct acpi_device {acpi_handle handle;};
struct acpi_thermal {struct acpi_device *device; unsigned long temp_dk,last_temp_dk;
                     int kelvin_offset; bool mipad2_tz00;};
struct thermal_zone_device {struct acpi_thermal *tz;};
struct iio_channel {int reserved;};
#define AE_OK 0
#define ACPI_FAILURE(n) ((n) != 0)
#define ACPI_SUCCESS(n) ((n) == 0)
#define THERMAL_TEMP_INVALID (-274000)
#define acpi_handle_debug(...) ((void)0)
#define IS_ERR(p) (!(p))
#define DIV_ROUND_CLOSEST(n,d) (((n) + (d)/2)/(d))
#define thermal_zone_device_priv(d) ((d)->tz)
#define deci_kelvin_to_millicelsius_with_offset(k,o) ((long)(k)*100-(o))
enum {DMI_SYS_VENDOR, DMI_PRODUCT_NAME, IIO_CHAN_INFO_PROCESSED, IIO_VAL_INT};
static int dmi, same_path, pmid, ready, acpi_error, provider, value, raw;
static int acpi_reads, reads, gets, releases;
#ifdef NO_IIO
#define IS_REACHABLE(n) 0
#else
#define IS_REACHABLE(n) 1
#endif
static bool dmi_match(int key, const char *val)
{
    assert(!strcmp(val, key == DMI_SYS_VENDOR ? "Xiaomi Inc" : "Mipad2"));
    return dmi & (1 << key);
}
static int acpi_get_handle(acpi_handle base,const char *path,acpi_handle *handle)
{
    assert(!base && !strcmp(path,"\\_TZ_.TZ00"));
    if (same_path < 0) return 1;
    *handle = &same_path;
    return 0;
}
static int acpi_evaluate_integer(acpi_handle base,const char *path,void *arg,
                                 unsigned long long *result)
{
    assert(!arg);
    if (base) {
        assert(!strcmp(path, "_TMP"));
        if (acpi_error == 1) return 1;
        *result = raw;
    } else if (!strcmp(path, "\\PMID")) {
        if (acpi_error == 2) return 1;
        *result = pmid;
    } else if (!strcmp(path, "\\_SB_.PCI0.I2C7.PMI5.AVBG")) {
        ++acpi_reads;
        if (acpi_error == 3) return 1;
        *result = !!(ready & 1);
    } else {
        assert(!strcmp(path, "\\_SB_.PCI0.I2C7.PMI5.AVBD"));
        ++acpi_reads;
        if (acpi_error == 4) return 1;
        *result = !!(ready & 2);
    }
    return 0;
}
#ifdef NO_IIO
struct iio_channel *iio_channel_get(void *,const char *);
int iio_read_channel_attribute(struct iio_channel *,int *,int *,int);
void iio_channel_release(struct iio_channel *);
#else
static struct iio_channel adc;
static struct iio_channel *iio_channel_get(void *dev,const char *name)
{
    assert(!dev && !strcmp(name,"mipad2-dptf-str2"));
    ++gets;
    return provider == 0 ? NULL : &adc;
}
static int iio_read_channel_attribute(struct iio_channel *chan,int *val,int *val2,int attr)
{
    assert(chan == &adc && !val2 && attr == IIO_CHAN_INFO_PROCESSED);
    ++reads;
    *val = value;
    return provider == 1 ? IIO_VAL_INT : -EIO;
}
static void iio_channel_release(struct iio_channel *chan)
{
    assert(chan == &adc);
    ++releases;
}
#endif
"""
test = r"""
int main(void)
{
    int cases = 0;
    for (dmi=0;dmi<4;++dmi)
    for (same_path=-1;same_path<=1;++same_path)
    for (pmid=2;pmid<4;++pmid)
    for (ready=0;ready<4;++ready)
    for (acpi_error=0;acpi_error<5;++acpi_error)
    for (provider=0;provider<3;++provider)
    for (raw=2732;raw<=2733;++raw) {
        struct acpi_device adev={same_path==1?(void *)&same_path:(void *)&pmid};
        struct acpi_thermal tz={.device=&adev,.temp_dk=2710,.kelvin_offset=273200};
        struct thermal_zone_device zone={.tz=&tz};
        int temp=INT_MIN, expect=(raw-2732)*100, ret;
        bool select=IS_REACHABLE(CONFIG_IIO)&&dmi==3&&same_path==1&&pmid==3&&acpi_error!=2;
        bool need=select&&raw==2732&&ready!=3&&acpi_error==0;
        bool sample=need&&provider==1;

        acpi_reads=reads=gets=releases=0; value=26942;
        tz.mipad2_tz00=acpi_thermal_mipad2_tz00(&adev);
        assert(tz.mipad2_tz00==select);
        ret=thermal_get_temp(&zone,&temp);
        if (acpi_error==1) {
            assert(ret==-ENODEV && temp==INT_MIN && !acpi_reads && !gets);
        } else {
            assert(!ret);
            if (select && raw==2732 && (acpi_error>=3 || (need && !sample)))
                expect=THERMAL_TEMP_INVALID;
            if (sample) expect=value;
            assert(temp==expect);
            assert(gets==need && reads==(need&&provider!=0) && reads==releases);
            assert(tz.temp_dk==(unsigned long)(sample?3001:raw));
            assert(tz.last_temp_dk==2710);
        }
        ++cases;
    }
    assert(cases==2880);
#ifndef NO_IIO
    /* One persistent zone, calibrated 0 C, then removing/rebinding supplier. */
    struct acpi_device adev={&same_path};
    struct acpi_thermal tz={.device=&adev,.kelvin_offset=273200};
    struct thermal_zone_device zone={.tz=&tz};
    int temp;
    dmi=3; same_path=1; pmid=3; acpi_error=0; ready=0; raw=2732;
    tz.mipad2_tz00=acpi_thermal_mipad2_tz00(&adev);
    for (int p=0;p<2;++p) {
        provider=1; value=p==0?0:-1750;
        assert(!thermal_get_temp(&zone,&temp) && temp==value);
        provider=0;
        assert(!thermal_get_temp(&zone,&temp) && temp==THERMAL_TEMP_INVALID);
    }
    provider=1; value=INT_MAX;
    assert(!thermal_get_temp(&zone,&temp) && temp==THERMAL_TEMP_INVALID);
    value=INT_MIN;
    assert(!thermal_get_temp(&zone,&temp) && temp==THERMAL_TEMP_INVALID);
#endif
}
"""
with tempfile.TemporaryDirectory() as work:
    fixture = Path(work) / "tz00.c"
    fixture.write_text(mock + "\n".join(function(n) for n in names) + test)
    for opt in ("-O0", "-O2"):
        for opts in ([], ["-DNO_IIO"]):
            out = Path(work) / "test"
            subprocess.run([os.environ.get("CC", "cc"), opt, "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=undefined", *opts, fixture, "-o", out], check=True)
            subprocess.run([out], check=True)
print("PASS: production TZ00 dispatch, 2,880 cases per build; IIO absent, missing, and rebound")
