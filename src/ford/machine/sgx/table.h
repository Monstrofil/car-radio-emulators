/*
 * The instruction formats: 64 bits, most significant first. A letter marks a
 * field, 0 and 1 are fixed, '-' is reserved. The first match counts.
 *
 * The bit strings are those of Vita3K (vita3k/shader/src/
 * usse_translator_entry.cpp, for the SGX543), except EMIT, which is from
 * captures of the SGX544 driver. KILL's 'w' is seen with GLSL's discard where
 * depth is not written; its lowest bits 'o' are then not 0 either. They change
 * nothing here. '?' marks bits whose meaning is not known but that are seen
 * set: the decoder reports them.
 *
 * Copyright (c) 2026 vp4r project
 * Portions copyright (C) 2026 Vita3K team
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define USSE_FORMATS(X) \
X(VMAD2,   "00000dpps-ry-cbawwwineeeemmookttffgghhhhhhzzjjllllllqqqqqquuuuuu") \
X(V32NMAD, "00001pppsrrydcbawwwwneeeemmoiittkkllffffffzzzzzzzggghhhhhhjjjjjj") \
X(V16NMAD, "00010pppsrrydcbawwwwneeeemmoiittkkllffffffzzzzzzzggghhhhhhjjjjjj") \
X(VMAD,    "00011pppsg1oderaaittnwwwwcbfhzkkjjllmmmmmmqqqquuuuvvxyAAAABBBBBB") \
X(VDP,     "00011pppsc0oderaagttnwwwwbflllkkhhiijjjjjjzzzzmmmqqqyyyxxxuuuuuu") \
X(VDUAL,   "0010cgsskdtpuuuunaaalriiiiwwwwmmffeebbbbbbbooohhjqvvxxyyyzzzzzzz") \
X(VCOMP,   "00110pppsddyenr-aaaaobbccmmff-ttkk--ggggggg-------hhhhhhh---wwww") \
X(VMOV,    "00111pppstrydecbmmaanoooiwwwwkllffgghhhhjjjjjjqqqqqquuuuuuvvvvvv") \
X(VPCK,    "01000pppsnuydercaaaaffftttmmmmbbkkllgggggggoohiijjqqqqqqvwwwwwwx") \
X(VTST,    "01001ppps-oydrceavttiizzmhhhnnbbkkffgggggggwlluuuujjjjjjjqqqqqqq") \
X(VTSTMSK, "01111ppps-oydtrcevuuiizzm-aa--bbnnkkfffffffwllgggghhhhhhhjjjjjjj") \
X(VBW,     "01ooopppsnrydecxaaaaittttthhbwkkffggjjjjjjjlllllllmmmmmmmqqqqqqq") \
X(SOP2,    "10000ppcsnaaderbmooofllggghhhittkkjjqqqqqqquvvwwxyzzzzzzzAAAAAAA") \
X(SOP2M,   "10010ppmsnccderbowwwwaalllfff-ttkkgguuuuuuu-------hhhhhhhiiiiiii") \
X(SOP3,    "10001ppcsnooderbmallfgghhhiiikttjjqquuuuuuuvvvvvvvwwwwwwwxxxxxxx") \
X(I8MAD,   "10011ppcsneedarbmtttuolfghijkqvvwwxxyyyyyyyzzzzzzzAAAAAAABBBBBBB") \
X(I16MAD,  "10100ppasnredbck-tttmmffoolhhgiijjqquuuuuuuvvvvvvvwwwwwwwxxxxxxx") \
X(I32MAD,  "10101pps-nrcdeba0tttif00yy000kgghhjjlllllllmmmmmmmoooooooqqqqqqq") \
X(I32MAD2, "11010ppp-nssdercbooo00iga0000kttffhhjjjjjjjlllllllmmmmmmmqqqqqqq") \
X(SMP,     "11100pppsn-ymrceffaaddlltbbggkhhiijjoooooooqqqqqqquuuuuuuvvvvvvv") \
X(PHAS,    "11111010s100eirc--matwwwppppppppbbnn--------xxxxxxoooooooddddddd") \
X(NOP,     "11111----000-e------n--101--------------------------------------") \
X(BR,      "11111ppps000e-----wynba00r----------------iloooooooooooooooooooo") \
X(SMLSI,   "11111010--01-n--ttttppppssssdrcieeeeeeeeaaaaaaaabbbbbbbbffffffff") \
X(SMBO,    "11111011--01-n--ddddddddddddssssssssssssrrrrrrrrrrrrcccccccccccc") \
X(KILL,    "11111001--110w0000000pp0000001101111oooooooooooooooooooooooooooo") \
X(LIMM,    "11111100sn10deiiiiiipppmmmmm--tt----uuuuuuuvvvvvvvvvvvvvvvvvvvvv") \
X(DEPTHF,  "11111011s-11recb----npp---tffa--kkddggggggghhhhhhhiiiiiiijjjjjjj") \
X(EMIT,    "11111011--10recb?ttt?????????a??kkddmmmmmmmhhhhhhhiiiiiiijjjjjjj") \
X(LDST,    "111oopppsnmycrbakkkkddeetgffihjlqquuvvvvvvvwwwwwwwxxxxxxxzzzzzzz")
