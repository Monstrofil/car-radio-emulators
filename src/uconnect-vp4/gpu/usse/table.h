/*
 * The instruction formats: 64 bits, most significant first. A letter marks a
 * field, 0 and 1 are fixed, '-' is reserved. The first match counts.
 *
 * The bit strings are those of Vita3K (vita3k/shader/src/
 * usse_translator_entry.cpp, for the SGX543), except EMIT, which is from
 * captures of the SGX544 driver, as is WDF, whose name only is from Vita3K, and
 * x in the tests: Vita3K has it as reserved, a program of the navigation sets it,
 * and in the formats around it is "nosched" there. w and o of KILL are from the
 * SGX544MP2's driver (OMAP5432), what they mean is not known. s of NOP is from
 * there too: where two ways meet, in the place of BR's "syncend". '?'
 * marks bits whose meaning is not known but that are seen set: the decoder
 * reports them.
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
X(VTST,    "01001pppsxoydrceavttiizzmhhhnnbbkkffgggggggwlluuuujjjjjjjqqqqqqq") \
X(VTSTMSK, "01111pppsxoydtrcevuuiizzm-aa--bbnnkkfffffffwllgggghhhhhhhjjjjjjj") \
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
X(NOP,     "11111---s000-e------n--101--------------------------------------") \
X(BR,      "11111ppps000e-----wynba00r----------------iloooooooooooooooooooo") \
X(SMLSI,   "11111010--01-n--ttttppppssssdrcieeeeeeeeaaaaaaaabbbbbbbbffffffff") \
X(SMBO,    "11111011--01-n--ddddddddddddssssssssssssrrrrrrrrrrrrcccccccccccc") \
X(KILL,    "11111001--110w0000000pp0000001101111oooooooooooooooooooooooooooo") \
X(WDF,     "11111001001000000000n0000000000000000000000000000000000000000000") \
X(LIMM,    "11111100sn10deiiiiiipppmmmmm--tt----uuuuuuuvvvvvvvvvvvvvvvvvvvvv") \
X(DEPTHF,  "11111011s-11recb----npp---tffa--kkddggggggghhhhhhhiiiiiiijjjjjjj") \
X(EMIT,    "11111011--10recb?ttt?????????a??kkddmmmmmmmhhhhhhhiiiiiiijjjjjjj") \
X(LDST,    "111oopppsnmycrbakkkkddeetgffihjlqquuvvvvvvvwwwwwwwxxxxxxxzzzzzzz")

/*
 * The SGX530 has an older instruction set (USSE1) in the same 64 bits. Its float
 * instructions are others; MOVC has the place of VDUAL. t: 0 move source 1; 3
 * source 1 if source 0 is 0, else source 2. The bits that are fixed here have not
 * been seen otherwise. See usse_decode_core for what it shares with the SGX544.
 */
#define USSE_FORMATS_SGX530(X) \
X(MOVC,    "00101000s000decx000100tt00000kffggjjuuuuuuuqqqqqqqooooooovvvvvvv")

/*
 * Fields that are accepted with any value and have no effect here: those that
 * Vita3K calls hints ("skipinv": not for pixels that only give derivatives,
 * "nosched"), and those that are reported, see UsseNote. A field that is missing
 * here makes tests/formats.c fail. VTST has a few more if it writes no result.
 */
#define USSE_IGNORED(X) \
X(VMAD2, "sn", "y") X(V32NMAD, "sn", "y") X(V16NMAD, "sn", "y") \
X(VMAD, "sn", "") X(VDP, "sn", "l") X(VDUAL, "k", "") X(VCOMP, "so", "y") \
X(VMOV, "sn", "y") X(VPCK, "sn", "uy") X(VTST, "sx", "oy") \
X(VTSTMSK, "sx", "oy") X(VBW, "sn", "ry") X(SOP2, "sn", "") \
X(SOP2M, "sn", "") X(SOP3, "sn", "") X(I8MAD, "sn", "") X(I16MAD, "sn", "") \
X(I32MAD, "n", "") X(I32MAD2, "n", "") X(SMP, "sn", "yh") X(PHAS, "", "") \
X(NOP, "n", "s") X(BR, "n", "swy") X(SMLSI, "n", "tps") X(SMBO, "n", "") \
X(KILL, "", "wo") X(WDF, "n", "") X(LIMM, "sn", "") X(DEPTHF, "sn", "") \
X(EMIT, "s", "") X(LDST, "sn", "mycjl") X(MOVC, "s", "")
