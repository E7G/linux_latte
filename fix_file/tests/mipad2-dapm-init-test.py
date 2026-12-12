#!/usr/bin/env python3
"""Compile the real board late-probe callback against a DAPM ordering model.

No hardware I/O. Models route sampling before link init, control creation,
same-value puts, and error propagation; hardware/acoustic tests stay separate.
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
source = (root / 'sound/soc/intel/boards/cht_bsw_rt5659.c').read_text()
start = source.index('static int cht_late_probe(')
brace = source.index('{', start)
depth, end = 1, brace + 1
while depth:
    depth += (source[end] == '{') - (source[end] == '}')
    end += 1
callback = source[start:end]
link_init = source[source.index('static int cht_codec_init('):source.index('static int cht_codec_fixup(')]
if 'RT5659_DIG_INF23_DATA' in link_init or '.late_probe = cht_late_probe' not in source:
    raise SystemExit('raw link-init mux write or missing card callback')

mock = r'''
#ifdef NDEBUG
#error This fixture requires active C assertions
#endif
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#define GFP_KERNEL 0
#define IS_ENABLED(symbol) (symbol)
#define CONFIG_SND_SOC_TFA989X bypass
#define CONFIG_SND_SOC_TFA98XX_XIAOMI factory
enum { DMI_SYS_VENDOR, DMI_PRODUCT_NAME };
static int bypass, factory, vendor, product;
static inline int dmi_match(int field, const char *value)
{
    if (field == DMI_SYS_VENDOR)
        return vendor && !strcmp(value, "Xiaomi Inc");
    assert(field == DMI_PRODUCT_NAME);
    return product && !strcmp(value, "Mipad2");
}
struct snd_ctl_elem_value { struct { struct { unsigned int item[2]; } enumerated; } value; };
struct snd_soc_card;
struct snd_kcontrol { struct snd_soc_card *card; };
struct snd_soc_card {
    unsigned int hw, path, control, widget_calls, puts;
    int widgets_ret, put_ret;
    int missing_control, created;
    struct snd_kcontrol mux, left, right;
    unsigned int channels[2], lookups;
    int missing_amp, fail_amp;
};
static int alloc_fail;
static void *kzalloc(size_t bytes, int flags)
{ (void)flags; return alloc_fail ? NULL : calloc(1, bytes); }
static void kfree(void *p) { free(p); }
static int snd_soc_dapm_new_widgets(struct snd_soc_card *c)
{
    c->widget_calls++;
    if (c->widgets_ret) return c->widgets_ret;
    if (!c->created) { c->control = c->hw; c->created = 1; }
    return 0;
}
static struct snd_kcontrol *snd_soc_card_get_kcontrol(struct snd_soc_card *c, const char *name)
{
    assert(c->created);
    if (!strcmp(name, "Left Amp Input") || !strcmp(name, "Right Amp Input")) {
        int amp = !strcmp(name, "Left Amp Input") ? 1 : 2;
        struct snd_kcontrol *k = amp == 1 ? &c->left : &c->right;
        c->lookups++;
        k->card = c;
        return c->missing_amp == amp ? NULL : k;
    }
    assert(!strcmp(name, "IF2 ADC Mux"));
    c->mux.card = c;
    return c->missing_control ? NULL : &c->mux;
}
static int snd_soc_dapm_put_enum_double(struct snd_kcontrol *k, struct snd_ctl_elem_value *v)
{
    struct snd_soc_card *c = k->card;
    unsigned int value = v->value.enumerated.item[0];
    if (k != &c->mux) {
        int i = k == &c->left ? 0 : 1;
        assert((!i || k == &c->right) && value <= 1);
        assert(c->control == 2 && c->lookups >= 2);
        assert(c->puts % 3 == (unsigned int)i + 1);
        c->puts++;
        if (c->fail_amp == i + 1) return -EIO;
        int changed = c->channels[i] != value;
        c->channels[i] = value;
        return changed;
    }
    int change = c->control != value || c->hw != value;
    c->puts++;
    if (c->put_ret) return c->put_ret;
    assert(value < 4);
    if (change) { c->hw = value; c->control = value; c->path = value; }
    return change;
}
'''
tests = r'''
int main(void)
{
    unsigned int initial;
    int errors[] = { -EIO, -ETIMEDOUT, -EREMOTEIO };
    struct snd_soc_card c;
    struct snd_ctl_elem_value v = { .value.enumerated.item = {2, 0} };

    /* Old order: routes sample reset=1; raw link-init write makes hw=2;
     * new control samples 2, so an ordinary same-value put cannot fix paths.
     */
    c = (struct snd_soc_card){ .hw=1, .path=1 };
    c.hw = 2;
    assert(!snd_soc_dapm_new_widgets(&c));
    assert(snd_soc_card_get_kcontrol(&c, "IF2 ADC Mux"));
    assert(!snd_soc_dapm_put_enum_double(&c.mux, &v));
    assert(c.hw == 2 && c.control == 2 && c.path == 1);

    /* New order keeps hw/path consistent until the real late-probe put. */
    for (initial=0; initial<4; initial++) {
        c = (struct snd_soc_card){ .hw=initial, .path=initial };
        assert(!cht_late_probe(&c));
        assert(c.hw == 2 && c.control == 2 && c.path == 2);
        assert(c.widget_calls == 1 && c.puts == 1);
        assert(!cht_late_probe(&c)); /* already-correct warm registration */
        assert(c.hw == 2 && c.control == 2 && c.path == 2);
    }
    for (unsigned int i=0; i<sizeof(errors)/sizeof(errors[0]); i++) {
        c = (struct snd_soc_card){ .hw=1, .path=1, .widgets_ret=errors[i] };
        assert(cht_late_probe(&c) == errors[i] && !c.puts && c.path == 1);
        c = (struct snd_soc_card){ .hw=1, .path=1, .put_ret=errors[i] };
        assert(cht_late_probe(&c) == errors[i] && c.path == 1);
    }
    c = (struct snd_soc_card){ .hw=1, .path=1, .missing_control=1 };
    assert(cht_late_probe(&c) == -ENODEV && !c.puts);
    c = (struct snd_soc_card){ .hw=1, .path=1 };
    alloc_fail = 1;
    assert(cht_late_probe(&c) == -ENOMEM && !c.puts);
    alloc_fail = 0;
    /* Include a wrong vendor, wrong product, both backend flags and neither.
     * None of those cases may even look up an amplifier mux. */
    for (int flags = 0; flags < 16; flags++) {
        bypass = flags & 1;
        factory = flags & 2;
        vendor = flags & 4;
        product = flags & 8;
        int stereo = flags == 13;
        for (int pair = 0; pair < 4; pair++) {
            unsigned int l = pair & 1, r = pair >> 1;
            c = (struct snd_soc_card){ .channels = {l, r} };
            for (unsigned int pass = 1; pass <= 2; pass++) {
                assert(!cht_late_probe(&c));
                assert(c.hw == 2 && c.control == 2 && c.path == 2);
                assert(c.channels[0] == (stereo ? 0 : l));
                assert(c.channels[1] == (stereo ? 1 : r));
                assert(c.lookups == pass * (stereo ? 2 : 0));
                assert(c.puts == pass * (stereo ? 3 : 1));
            }
        }
    }
    bypass = vendor = product = 1;
    factory = 0;
    for (int amp = 1; amp <= 2; amp++) {
        c = (struct snd_soc_card){ .missing_amp = amp };
        assert(cht_late_probe(&c) == -ENODEV && !c.puts);
        c = (struct snd_soc_card){ .fail_amp = amp };
        assert(cht_late_probe(&c) == -EIO && c.puts == (unsigned int)amp + 1);
    }
    c = (struct snd_soc_card){ .put_ret = -EIO };
    assert(cht_late_probe(&c) == -EIO && c.puts == 1);
    puts("PASS late-probe model: DAC_REF, stereo defaults, backend/DMI gates, failures");
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='mipad2-dapm-init-') as temp:
    cfile, binary = Path(temp)/'test.c', Path(temp)/'test'
    cfile.write_text(mock + callback + tests)
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=c11','-Wall','-Wextra','-Werror',str(cfile),'-o',str(binary)],check=True)
    subprocess.run([str(binary)],check=True)
