# NVN shader control data

What Biwa knows of the control data an NVN game passes with each shader stage
(`NVNshaderData::control`, the CPU pointer beside the code's GPU address). Its layout is not
public: everything here was read from a retail game's first program (one vertex and one fragment
stage, set with `nvnProgramSetShadersExt`), by comparing the control words with the stage's code
and the constant buffers its instructions read. Fields marked *seen* are values only; a field is
*confirmed* when the data around it agrees with what it is said to be.

## The stage's data (GPU memory)

| Offset | Size | What | |
|---|---|---|---|
| 0x00 | 0x30 | starts with 0x12345678, then zeros | seen |
| 0x30 | 0x50 | the Maxwell shader program header (SPH) | confirmed (stage type, attribute maps) |
| 0x80 | | the code, in 32-byte bundles from here | confirmed (yuzu's decoder reads it to EXIT) |
| control 0x700 | to control 0x704 | the compiler's constants: the shader reads them as constant buffer 1 | confirmed |

The fragment stage reads `c1[0x0]`, `c1[0x4]` and `c1[0x8]` (HADD2, FMNMX), and nothing binds
c1 with `nvnCommandBufferBindUniformBuffer` before it draws; its data at 0x300 holds 0.25,
0.008 and 0.99999 (`0x3E800000 0x3C03126F 0x3F7FFF58`), where control 0x700 says the constants
start. So the driver binds c1 to the stage's own constants; Biwa does the same.

## The control data (CPU memory, 0x880 bytes)

| Offset | Vertex | Fragment | What | |
|---|---|---|---|---|
| 0x000 | 0x98761234 | 0x98761234 | magic | seen |
| 0x004 | 1 | 1 | | seen |
| 0x008 | 0x10 | 0x10 | | seen |
| 0x00C | 0x120 | 0x120 | | seen |
| 0x010 | 0xB | 0xB | | seen |
| 0x014 | 0x878 | 0x878 | | seen |
| 0x020 | 0x880 | 0x880 | the control data's size (the two lie 0x880 bytes apart) | seen |
| 0x6F0 | 0x880 | 0x880 | | seen |
| 0x6F8 | 0x90 | 0x210 | bytes from the SPH to the code's end (0x50 + the code) | confirmed |
| 0x6FC | 0 | 0xC | the constants the code reads, in bytes | seen (the fragment reads 12) |
| 0x700 | 0x100 | 0x300 | where the constants start in the data | confirmed |
| 0x704 | 0x100 | 0x400 | where they end (the vertex stage has none) | seen |
| 0x708 | 0x30 | 0x30 | where the SPH starts in the data | confirmed |
| 0x70C | 4 | 9 | | seen (perhaps registers: the code uses R0–R1 and R0–R8) |
| 0x714, 0x734 | 0, 0 | 1, 1 | | seen |
| 0x788 | 1 | 1 | | seen |
| 0x790 | 0x00220014 | 0x00220014 | | seen |
| 0x794 | 8 | 8 | | seen |
| 0x7C8, 0x7E8 | 0x880 | 0x880 | | seen |
| 0x7D0–0x7E7 | | | 24 bytes that differ per stage: a hash | seen |
| 0x7F4 | 0xC | 0xC | | seen |
| 0x830 | 0x10000 | 0x10000 | | seen |

Every other word is 0 in both.

## Compute stages

A compute stage's data starts with 0x12345679 instead and has no program header; its code starts
where control 0x708 says (0x100 in the stages seen). Of its control data:

| Offset | What | |
|---|---|---|
| 0x700, 0x704 | the compiler's constants' start and end, as for the other stages | seen |
| 0x708 | where the code starts in the data | confirmed (the code decodes from there to EXIT) |
| 0x70C | differs per program | seen (perhaps registers, as above) |
| 0x748, 0x74C, 0x750 | the workgroups' size in x, y and z | seen (each program's own, all nonzero) |

No compute stage seen uses shared or local memory.

## What Biwa reads

`nvnProgramSetShaders` and `nvnProgramSetShadersExt` read the SPH offset (0x708), which must be
0x30, and the constants' start and end (0x700, 0x704); for a compute stage, alone in its program,
the code's start (0x708, a multiple of 32), the constants and the workgroups' size (0x748–0x750); draws with the program bind each stage's
constants, from 0x700 to 0x704 of its data, as its constant buffer 1. Anything else in the control
data is not read yet.
