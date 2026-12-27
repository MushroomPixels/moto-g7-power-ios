/*
 * ir3asm: assemble ir3 shader text for the Adreno 506 (gpu id 506) into raw
 * machine code, on the PC, with Mesa's freedreno ir3 assembler (MIT,
 * built in build/mesa by tools/oceangpu/build-ir3asm.sh).
 *
 *   ir3asm IN.asm OUT.bin
 *
 * Prints the sizes and register footprint the SP_*_CTRL_REG0 / HLSQ
 * registers need: instruction count, dwords, max full / half register.
 * The assembler treats every program as a compute kernel; the encoding of
 * the instructions is the same for vertex and fragment shaders.
 */
#include <stdio.h>
#include <stdlib.h>

#include "freedreno_dev_info.h"
#include "ir3/ir3_assembler.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_shader.h"

int
main(int argc, char **argv)
{
	if (argc != 3) {
		fprintf(stderr, "usage: %s IN.asm OUT.bin\n", argv[0]);
		return 2;
	}
	struct fd_dev_id id = { .gpu_id = 506, .chip_id = 0x05000600 };
	const struct fd_dev_info *info = fd_dev_info_raw(&id);
	if (!info) {
		fprintf(stderr, "no dev info for a506\n");
		return 1;
	}
	struct ir3_compiler_options opts = { 0 };
	struct ir3_compiler *c = ir3_compiler_create(NULL, &id, info, &opts);
	FILE *in = fopen(argv[1], "r");
	if (!c || !in) {
		perror(argv[1]);
		return 1;
	}
	struct ir3_kernel_info kinfo = { 0 };
	struct ir3_shader *sh = ir3_parse_asm(c, &kinfo, in);
	fclose(in);
	if (!sh) {
		fprintf(stderr, "%s: assembler failed\n", argv[1]);
		return 1;
	}
	struct ir3_shader_variant *v = sh->variants;
	FILE *out = fopen(argv[2], "wb");
	if (!out || fwrite(v->bin, 4, v->info.sizedwords, out) != v->info.sizedwords || fclose(out) != 0) {
		perror(argv[2]);
		return 1;
	}
	printf("%s: %u instructions (%u expanded), %u dwords, max_reg %d, max_half_reg %d\n", argv[2],
	    v->instrlen, v->info.instrs_count, v->info.sizedwords, v->info.max_reg, v->info.max_half_reg);
	return 0;
}
