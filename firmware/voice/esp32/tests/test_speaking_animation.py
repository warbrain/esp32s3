# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Exercise real speaking controller and renderer without ESP-IDF or hardware."""
import os
import re
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class SpeakingAnimation(unittest.TestCase):
    def test_interruptions_pauses_silent_captions_and_long_responses(self):
        source = r'''
#include <assert.h>
#include <math.h>
#include "voice_speaking.h"
static float hands(const voice_speaking_t *s) { return s->lift[0]+s->lift[1]+s->extend[0]+s->extend[1]; }
int main(void) {
    /* Every possible cutoff settles promptly; it never finishes a queued pair. */
    for (int cut=1;cut<180;cut++) {
        voice_speaking_t s={0};
        for(int i=0;i<cut;i++) voice_speaking_update(&s,true,.04f,i*.04f,.6f);
        for(int i=0;i<15;i++) voice_speaking_update(&s,false,.04f,i*.04f,0);
        assert(!s.active && hands(&s)<.01f);
    }
    voice_speaking_t s={0};
    bool right=false, left=false, steps=false, open=false, rest=false;
    unsigned previous=VOICE_SPEAK_REST, sequence[40]={0}, actions=0;
    for(int i=0;i<1500;i++) {
        voice_speaking_update(&s,true,.04f,i*.04f,.6f);
        right |= s.action==VOICE_SPEAK_RAISE_RIGHT && s.lift[1]>.7f;
        left |= s.action==VOICE_SPEAK_RAISE_LEFT && s.lift[0]>.7f;
        if(s.action==VOICE_SPEAK_RAISE_RIGHT && s.time>.3f) assert(s.side==1 && s.lift[0]<.1f);
        if(s.action==VOICE_SPEAK_RAISE_LEFT && s.time>.3f) assert(s.side==0 && s.lift[1]<.1f);
        steps |= s.action==VOICE_SPEAK_STEPS && s.inward[s.side]>.7f;
        open |= s.action==VOICE_SPEAK_OPEN && s.extend[0]>.7f && s.extend[1]>.7f;
        if(s.action!=VOICE_SPEAK_REST && s.action!=previous && actions<40) sequence[actions++]=s.action;
        previous=s.action;
        rest |= i>50 && s.action==VOICE_SPEAK_REST && hands(&s)<.05f;
        for(int j=0;j<2;j++) {
            assert(s.lift[j]>=0 && s.lift[j]<=1); assert(s.extend[j]>=0 && s.extend[j]<=1);
            assert(s.inward[j]>=0 && s.inward[j]<=1); assert(fabsf(s.wrist[j])<=1);
        }
    }
    assert(right && left && steps && open && rest && actions>=9);
    /* Left and right raises are separate actions with other actions between. */
    for(unsigned i=0;i<actions;i++) assert(sequence[i]==VOICE_SPEAK_RAISE_RIGHT+i%4);
    /* A real pause closes down motion; sustained silent caption pacing still
       gets gestures and articulation without requiring voice energy. */
    s=(voice_speaking_t){0};
    for(int i=0;i<15;i++) voice_speaking_update(&s,true,.04f,i*.04f,.7f);
    for(int i=15;i<45;i++) voice_speaking_update(&s,true,.04f,i*.04f,0);
    assert(hands(&s)<.01f && s.energy<.001f && s.mouth<.001f);
    unsigned resumed=0;
    for(int i=45;i<95;i++) {
        voice_speaking_update(&s,true,.04f,i*.04f,.7f);
        if(!resumed && s.action!=VOICE_SPEAK_REST) resumed=s.action;
    }
    assert(resumed==VOICE_SPEAK_STEPS);
    s=(voice_speaking_t){0};
    float peak=0, mouth_min=1, mouth_max=0, brow_max=0, wide_max=0, gaze_max=0;
    for(int i=0;i<250;i++) {
        voice_speaking_update(&s,true,.04f,i*.04f,0);
        if(hands(&s)>peak) peak=hands(&s);
        if(s.mouth<mouth_min) mouth_min=s.mouth;
        if(s.mouth>mouth_max) mouth_max=s.mouth;
        if(s.brow>brow_max) brow_max=s.brow;
        if(s.eye_wide>wide_max) wide_max=s.eye_wide;
        if(fabsf(s.gaze)>gaze_max) gaze_max=fabsf(s.gaze);
    }
    assert(peak>.7f && s.energy==0);
    /* Custom avatars read this shared range; a renderer softens it itself. */
    assert(mouth_max>.5f && mouth_min<.05f && brow_max>.5f && wide_max>.4f && gaze_max>.4f);
    /* Brief replies must rotate their openers too. */
    s=(voice_speaking_t){0};
    for(unsigned reply=0;reply<8;reply++) {
        unsigned opener=0;
        for(int i=0;i<13;i++) {
            voice_speaking_update(&s,true,.04f,i*.04f,.6f);
            if(!opener && s.action!=VOICE_SPEAK_REST) opener=s.action;
        }
        assert(opener==VOICE_SPEAK_RAISE_RIGHT+reply%4);
        for(int i=0;i<15;i++) voice_speaking_update(&s,false,.04f,i*.04f,0);
    }
    /* Preview warm-up at an unchanged mode time must not consume the opener. */
    s=(voice_speaking_t){0};
    for(int i=0;i<40;i++) voice_speaking_update(&s,true,.04f,0,0);
    assert(s.action==VOICE_SPEAK_REST && hands(&s)==0 && s.mouth==0);
    return 0;
}
'''
        self.compile_run(source)

    def test_real_renderer_stays_in_bounds_across_repeated_state_changes(self):
        source = r'''
#include "voice_pixel.h"
static uint16_t pixels[64*64];
int main(void) {
    voice_pixel_set_size(64);
    for(int i=0;i<2000;i++) {
        float mt=(i%150)*.04f;
        voice_pose_t p={.t=i*.04f+1,.mode_t=mt,.mode=(i%150)<100 ? VOICE_MODE_SPEAKING : VOICE_MODE_LISTENING,
                      .level=(i%20)<12 ? .8f : 0};
        voice_pixel_render(&p);
        voice_pixel_scale(pixels,64,0,63,0,63);
    }
    /* Voice, a pause long enough for the closed-eye smile, then voice again. */
    for(int i=0;i<100;i++) {
        voice_pose_t p={.t=100+i*.04f,.mode_t=i*.04f,.mode=VOICE_MODE_SPEAKING,
                      .level=(i<25 || i>=60) ? .8f : 0};
        voice_pixel_render(&p);
        voice_pixel_scale(pixels,64,0,63,0,63);
    }
    return 0;
}
'''
        self.compile_run(source, renderer=True)

    def test_native_cell_samples_match_scaled_frame(self):
        source = r'''
#include <assert.h>
#include "voice_pixel.h"

static uint16_t scaled[512];
static uint16_t cells[VOICE_PX_W];

int main(void) {
    const int sizes[] = {64, 128, 191, 192, 320, 448, 466, 512};
    for (int frame = 0; frame < 56; frame++) {
        const voice_pose_t pose = {
            .mode = (voice_mode_t)((frame / 8) % VOICE_MODE_COUNT),
            .t = frame * 0.04f,
            .mode_t = (frame % 8) * 0.04f,
            .level = (frame % 8) * 0.1f,
            .happy = frame % 2 ? 0.0f : 0.4f,
            .working = frame % 2,
        };
        voice_pixel_render(&pose);
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
            const int size = sizes[i];
            voice_pixel_set_size(size);
            for (int row = 0; row < VOICE_PX_H; row++) {
                const int y = (row * size + VOICE_PX_H - 1) / VOICE_PX_H;
                voice_pixel_scale(scaled, size, 0, size - 1, y, y);
                assert(voice_pixel_cell_row(cells, row));
                for (int x = 0; x < VOICE_PX_W; x++) {
                    assert(cells[x] == scaled[(x * size + VOICE_PX_W - 1) / VOICE_PX_W]);
                }
            }
        }
    }
    return 0;
}
'''
        self.compile_run(source, renderer=True)

    def test_voice_expressions_are_distinct_and_leave_status_art_intact(self):
        source = r'''
#include <assert.h>
#include <string.h>
#include "voice_pixel.h"

static uint16_t frames[VOICE_EXPRESSION_ANGRY + 1][VOICE_PX_H][VOICE_PX_W];

static void capture(voice_pose_t pose, uint16_t frame[VOICE_PX_H][VOICE_PX_W]) {
    voice_pixel_render(&pose);
    for (int y = 0; y < VOICE_PX_H; ++y) assert(voice_pixel_cell_row(frame[y], y));
}

int main(void) {
    voice_pose_t pose = {.mode = VOICE_MODE_LISTENING, .t = .2f, .mode_t = .1f, .level = .4f};
    for (int expression = VOICE_EXPRESSION_NONE; expression <= VOICE_EXPRESSION_ANGRY; ++expression) {
        pose.expression = (voice_expression_t)expression;
        capture(pose, frames[expression]);
        for (int previous = 0; previous < expression; ++previous) {
            assert(memcmp(frames[previous], frames[expression], sizeof(frames[0])) != 0);
        }
        /* The listening aura and body outside the eyes, brows and mouth stay put. */
        assert(memcmp(frames[0], frames[expression], sizeof(frames[0][0]) * 12) == 0);
        assert(memcmp(frames[0][36], frames[expression][36], sizeof(frames[0][0]) * (VOICE_PX_H - 36)) == 0);
    }
    pose.mode = VOICE_MODE_ERROR;
    pose.expression = VOICE_EXPRESSION_NONE;
    capture(pose, frames[0]);
    pose.expression = VOICE_EXPRESSION_HAPPY;
    capture(pose, frames[1]);
    assert(memcmp(frames[0], frames[1], sizeof(frames[0])) == 0);
    return 0;
}
'''
        self.compile_run(source, renderer=True)

    def test_local_voice_audio_distinguishes_vowels_and_pauses(self):
        harness = (ROOT / 'tests/voice_mouth_harness.c').read_text()
        voice_mouth = ROOT / 'components/voice/local_voice/voice_mouth.c'
        self.compile_run(harness, extra_sources=(voice_mouth,))

    def test_local_voice_mouth_shapes_differ_at_the_same_level(self):
        source = r'''
#include <assert.h>
#include <string.h>
#include "voice_pixel.h"

/* Compare the lower face from the same renderer the watch uses. */
enum { SIZE = 192, TOP = 100, HEIGHT = 37 };
static uint16_t mouths[4][SIZE * HEIGHT];

int main(void) {
    voice_pose_t pose = {
        .mode = VOICE_MODE_SPEAKING,
        .t = 1.0f,
        .mode_t = 1.0f,
        .level = .72f,
        .voice_accent = 0xc2ab96,
    };
    for (int shape = VOICE_MOUTH_CLOSED; shape <= VOICE_MOUTH_ROUND; ++shape) {
        pose.mouth_pose = (voice_mouth_pose_t)shape;
        for (int i = 0; i < 12; ++i) {
            pose.t += .04f;
            pose.mode_t += .04f;
            voice_pixel_render(&pose);
        }
        voice_pixel_voice_scale(mouths[shape], SIZE, SIZE, 0, SIZE - 1, TOP, TOP + HEIGHT - 1);
        for (int previous = VOICE_MOUTH_CLOSED; previous < shape; ++previous) {
            assert(memcmp(mouths[previous], mouths[shape], sizeof(mouths[shape])) != 0);
        }
    }
    return 0;
}
'''
        self.compile_run(source, renderer=True)

    def test_local_voice_mouth_damage_matches_full_repaint(self):
        source = r'''
#include <assert.h>
#include <string.h>
#include "voice_pixel.h"

enum { MAX_SIZE = 466, STRIDE = MAX_SIZE + 2 };
static uint16_t full[STRIDE * MAX_SIZE], partial[STRIDE * MAX_SIZE];

static void advance(voice_pose_t *pose)
{
    pose->t += .04f;
    pose->mode_t += .04f;
    voice_pixel_render(pose);
}

int main(void)
{
    const int sizes[] = {64, 191, 256, MAX_SIZE};
    const voice_mouth_pose_t shapes[] = {
        VOICE_MOUTH_OPEN, VOICE_MOUTH_WIDE, VOICE_MOUTH_ROUND, VOICE_MOUTH_CLOSED,
    };
    voice_pose_t pose = {.level = .72f, .voice_accent = 0xc2ab96};
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        const int size = sizes[i];
        pose.mode = VOICE_MODE_SPEAKING;
        pose.mouth_pose = VOICE_MOUTH_CLOSED;
        for (int step = 0; step < 20; ++step) advance(&pose);
        voice_pixel_voice_scale(partial, STRIDE, size, 0, size - 1, 0, size - 1);

        unsigned updates = 0;
        for (unsigned shape = 0; shape < sizeof(shapes) / sizeof(shapes[0]); ++shape) {
            pose.mouth_pose = shapes[shape];
            for (int step = 0; step < 12; ++step) {
                const uint32_t previous = voice_pixel_voice_revision();
                advance(&pose);
                if (voice_pixel_voice_revision() == previous) continue;
                voice_pixel_damage_t dirty;
                assert(!voice_pixel_voice_damage(previous - 1, size, &dirty));
                assert(voice_pixel_voice_damage(previous, size, &dirty));
                assert(dirty.x1 >= 0 && dirty.x1 <= dirty.x2 && dirty.x2 < size);
                assert(dirty.y1 >= 0 && dirty.y1 <= dirty.y2 && dirty.y2 < size);
                assert((dirty.x2 - dirty.x1 + 1) * (dirty.y2 - dirty.y1 + 1) * 10 < size * size);
                voice_pixel_voice_scale(partial + dirty.y1 * STRIDE + dirty.x1, STRIDE, size,
                                       dirty.x1, dirty.x2, dirty.y1, dirty.y2);
                voice_pixel_voice_scale(full, STRIDE, size, 0, size - 1, 0, size - 1);
                for (int row = 0; row < size; ++row) {
                    assert(memcmp(full + row * STRIDE, partial + row * STRIDE, size * sizeof(full[0])) == 0);
                }
                ++updates;
            }
        }
        assert(updates > 4);

        pose.mouth_pose = VOICE_MOUTH_OPEN;
        advance(&pose);
        uint32_t previous = voice_pixel_voice_revision();
        pose.mode = VOICE_MODE_IDLE;
        advance(&pose);
        assert(voice_pixel_voice_revision() != previous);
        voice_pixel_damage_t dirty;
        assert(!voice_pixel_voice_damage(previous, size, &dirty));

        previous = voice_pixel_voice_revision();
        voice_pixel_set_background(0x143257u + i);
        advance(&pose);
        assert(voice_pixel_voice_revision() != previous);
        assert(!voice_pixel_voice_damage(previous, size, &dirty));
    }
    return 0;
}
'''
        self.compile_run(source, renderer=True)

    def test_avatar_prompt_allows_the_default_avatars_includes(self):
        """avatar.py sends the default renderer as the file to start from."""
        prompt = (ROOT / 'tools/voice/avatar_prompt.md').read_text()
        rule = prompt.split('Include only', 1)[1].split('\n\n', 1)[0]
        allowed = set(re.findall(r'(<[\w./]+>|"[\w./]+")', rule))
        used = set(re.findall(r'^#include\s+(<[^>]+>|"[^"]+")', (ROOT / 'avatar/voice_pixel.c').read_text(), re.M))
        self.assertLessEqual(used, allowed)

    def compile_run(self, source, renderer=False, extra_sources=()):
        with tempfile.TemporaryDirectory() as directory:
            p=Path(directory)
            (p/'test.c').write_text(source)
            cmd=shlex.split(os.environ.get('CC','cc'))+['-O1','-g','-Wall','-Wextra','-Werror',
                 '-fsanitize=address,undefined','-fno-sanitize-recover=all',
                 '-I',str(ROOT/'components/voice'),str(p/'test.c')]
            if renderer: cmd.append(str(ROOT/'avatar/voice_pixel.c'))
            cmd.extend(map(str, extra_sources))
            binary = p / ('test.exe' if os.name == 'nt' else 'test')
            if os.name != 'nt':
                cmd.append('-lm')
            build = subprocess.run(cmd + ['-o', str(binary)], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result=subprocess.run([str(binary)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)


if __name__ == '__main__':
    unittest.main()
