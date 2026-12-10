# SPDX-License-Identifier: GPL-2.0-only
"""Host fixture for the Mi Pad 2 full/discharging flag overlap."""
from pathlib import Path
import argparse
import subprocess,tempfile
cli=argparse.ArgumentParser(description=__doc__)
cli.add_argument("--source", type=Path, default=Path(__file__).resolve().parents[2]/"drivers/power/supply/bq27xxx_battery.c")
source=cli.parse_args().source.read_text()
def body(name):
    start=source.index(name)
    return source[start:source.index("\n}",start)+2]
code=r"""
#include <stdbool.h>
#include <assert.h>
#include <stdint.h>
#include <string.h>
typedef int16_t s16;
enum { BQ27XXX_O_ZERO=1,BQ27Z561_O_BITS=2,BQ27000_FLAG_FC=32,BQ27Z561_FLAG_FC=16,BQ27XXX_FLAG_FC=512,BQ27000_FLAG_CHGS=128,BQ27XXX_FLAG_DSC=1,BQ2752X=9,
 BQ27XXX_REG_AI=20,BQ27XXX_REG_FLAGS=10,BQ27XXX_CURRENT_CONSTANT=100,BQ27XXX_RS=10,
 DMI_SYS_VENDOR,DMI_PRODUCT_NAME,POWER_SUPPLY_STATUS_DISCHARGING,POWER_SUPPLY_STATUS_CHARGING,POWER_SUPPLY_STATUS_FULL,POWER_SUPPLY_STATUS_NOT_CHARGING};
struct bq27xxx_device_info {int opts,chip;};
union power_supply_propval {int intval;};
struct bq27xxx_reg_cache {int flags;};
#define dev_err(...) ((void)0)
#define dev_dbg(...) ((void)0)
static int word,regflags,board;
static int bq27xxx_read(struct bq27xxx_device_info*d,int n,bool single){(void)d;(void)single;return n==20?word:regflags;}
static __attribute__((unused)) bool dmi_match(int field,const char *val){return (board&(field==DMI_SYS_VENDOR?1:2))&&!strcmp(val,field==DMI_SYS_VENDOR?"Xiaomi Inc":"Mipad2");}
"""
code+="\n"+body("static bool bq27xxx_battery_is_full(")+"\n"+body("static int bq27xxx_battery_current_and_status(")
code+=r"""
int main(void){
 int cases=0;
 for(int chip=8;chip<=9;chip++)for(board=0;board<4;board++)for(int fc=0;fc<2;fc++)
 for(int dsg=0;dsg<2;dsg++)for(int sign=-1;sign<=1;sign++)for(int cached=0;cached<2;cached++){
   regflags=(fc?512:0)|(dsg?1:0)|0x28;word=(uint16_t)(sign*836);
   struct bq27xxx_device_info d={.chip=chip}; struct bq27xxx_reg_cache cache={regflags};
   union power_supply_propval current={0},status={0};
   int expected=fc?POWER_SUPPLY_STATUS_FULL:sign<0?POWER_SUPPLY_STATUS_DISCHARGING:sign>0?POWER_SUPPLY_STATUS_CHARGING:POWER_SUPPLY_STATUS_NOT_CHARGING;
   if(chip==9&&board==3&&fc&&dsg&&sign<0)expected=POWER_SUPPLY_STATUS_DISCHARGING;
   if(bq27xxx_battery_current_and_status(&d,&current,&status,cached?&cache:0)||current.intval!=sign*836000||status.intval!=expected)return 1;
   cases++;
 }
 return cases==192?0:2;
}
"""
with tempfile.TemporaryDirectory() as td:
 p=Path(td); f=p/"fixture.c"; f.write_text(code)
 for opt in ("-O0","-O2"):
    exe=p/"fixture"
    subprocess.run(["cc",opt,"-Wall","-Werror","-fsanitize=undefined",f,"-o",exe],check=True)
    subprocess.run([exe],check=True)
print("PASS: board, chip, FC/DSG, current sign and cache; 192 cases at O0 and O2")