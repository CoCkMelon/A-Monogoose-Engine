/* baked by tools/dlg2c.c from benches/fixtures/dialogue_small.yaml - do not edit */
#include "ame/dialogue.h"
const ame_dialogue_scene bench_dialogue_small = {
    .name = "bench_small",
    .speaker_count = 3,
    .alias[0] = "G", .display[0] = "Glitcher",
    .alias[1] = "V", .display[1] = "Venera",
    .alias[2] = "K", .display[2] = "Kettle",
    .count = 8,
    .line[0] = { .speaker = "Glitcher", .text = "Line 0. With enough skill anything is fun.", .label = "", .portrait = "", .on_count = 0, .choice_count = 0 },
    .line[1] = { .speaker = "Glitcher", .text = "Line 1. With enough skill anything is fun.", .label = "", .portrait = "", .on_count = 0, .choice_count = 0 },
    .line[2] = { .speaker = "Glitcher", .text = "Line 2. With enough skill anything is fun.", .label = "", .portrait = "", .on_count = 0, .choice_count = 0 },
    .line[3] = { .speaker = "Venera", .text = "Beat 3. Press ENTER.", .label = "", .portrait = "worried", .on_count = 2, .on[0] = "unlock_car_jump", .on[1] = "play_chime", .choice_count = 0 },
    .line[4] = { .speaker = "Venera", .text = "Line 4. With enough skill anything is fun.", .label = "", .portrait = "", .on_count = 0, .choice_count = 0 },
    .line[5] = { .speaker = "Venera", .text = "", .label = "", .portrait = "", .on_count = 0, .choice_count = 2, .choice[0] = { .button = "Keep going", .target = "" }, .choice[1] = { .button = "Stop here", .target = "" } },
    .line[6] = { .speaker = "Venera", .text = "Line 6. With enough skill anything is fun.", .label = "", .portrait = "", .on_count = 0, .choice_count = 0 },
    .line[7] = { .speaker = "Venera", .text = "Line 7. With enough skill anything is fun.", .label = "", .portrait = "", .on_count = 0, .choice_count = 0 },
};
