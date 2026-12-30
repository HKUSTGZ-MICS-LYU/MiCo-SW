# Make

CC = gcc # gcc, clang
OBJDUMP = objdump

MICO_DIR = MiCo-Lib

MICO_INCLUDES = $(MICO_DIR)/include $(MICO_DIR)/test
MICO_SOURCES = $(wildcard $(MICO_DIR)/src/*.c)
MICO_SOURCES += $(wildcard $(MICO_DIR)/src/mico/*.c)

OPT ?=
TARGET ?= host

CFLAGS ?=

CFLAGS += -O3
# CFLAGS += -Wall
LDFLAGS = -lm

# (Optional) Address Sanitizer
# CFLAGS += -fsanitize=address -static-libasan

# (Optional) Section GC
CFLAGS += -ffunction-sections -fdata-sections
LDFLAGS += -Wl,--gc-sections

# External sources/headers/flags for a project built against this Makefile
# (for example the Embench benchmark copied into a run workspace). These are
# appended, never assigned, so a command-line value cannot drop -march/-mabi.
EXTRA_SOURCES ?=
EXTRA_INCLUDES ?=
EXTRA_CFLAGS ?=
# Flags that must follow target-provided flags such as -march. This is useful
# for compiler feature macros whose values are derived from -march.
EXTRA_CFLAGS_LATE ?=

INCLUDES = $(MICO_INCLUDES) ./ $(EXTRA_INCLUDES)
CFLAGS += $(EXTRA_CFLAGS)

BUILD = build
MAIN = main

TEST_NUM ?= 1 # Not used by host

# RISC-V
RISCV_PREFIX = riscv64-unknown-elf
RISCV_SOURCE ?= 

# Targets
include $(MICO_DIR)/targets/common.mk
include $(MICO_DIR)/targets/$(TARGET).mk
CFLAGS += $(EXTRA_CFLAGS_LATE)

PROGRAM := $(MAIN)
ifeq ($(MAIN),cactus)
# Keep large, case-specific ELFs out of the shared MAIN namespace. The RV32
# simulator loads all segments directly into RAM; no heap or OS is required.
PROGRAM := $(BUILD)/cactus
ifeq ($(strip $(CACTUS_CASE)),)
$(error Set CACTUS_CASE to the directory from python -m deploy.cactus_vexii prepare)
endif
CACTUS_CASE_ABS := $(abspath $(CACTUS_CASE))
CFLAGS += -DCACTUS_HEADER=\"$(CACTUS_CASE_ABS)/case.h\" -ffp-contract=off -fno-strict-aliasing
ifeq ($(CACTUS_PROBE),1)
CFLAGS += -DCACTUS_PROBE
endif
# Batch the Q.K rows of a head without repacking the KV cache. The default
# remains the per-key kernel used by the original instruction-count checks.
CACTUS_QK_BATCH ?= 0
ifeq ($(CACTUS_QK_BATCH),1)
ifneq ($(TARGET):$(filter-out ref,$(OPT)),vexii_soc:cfu)
ifneq ($(TARGET):$(filter-out ref,$(OPT)),host:)
$(error CACTUS_QK_BATCH=1 requires vexii_soc OPT=cfu or host OPT=ref)
endif
endif
CFLAGS += -DCACTUS_QK_BATCH=1
else ifneq ($(CACTUS_QK_BATCH),0)
$(error CACTUS_QK_BATCH must be 0 or 1)
endif
ifeq ($(TARGET),vexii)
HEAP_SIZE = 0
CFLAGS += -DUSE_GP
LDFLAGS := -Wl,--defsym=__stack_size=524288 $(LDFLAGS)
endif
.PHONY: cactus-relink
NEEDLE_DEPS := cactus-relink $(CACTUS_CASE_ABS)/case.h $(CACTUS_CASE_ABS)/case.bin
endif

ifeq ($(TARGET),vexii_soc)
ifeq ($(MAIN),tests/vpu_schedule_test)
ifneq ($(SPRAM):$(MABI):$(filter-out ref,$(OPT)),1:ilp32f:cfu)
$(error VPU schedule test needs SPRAM=1 RV32F OPT='cfu ref')
endif
HEAP_SIZE = 0
STACK_SIZE = 512K
CFLAGS += -DUSE_GP -finline -fno-builtin-strlen -ffp-contract=off -fno-strict-aliasing
endif
ifneq ($(filter cactus tests/cactus_qk_test tests/cactus_planes_test tests/needle_vexii_test,$(MAIN)),)
# Cactus uses the split code / data RAM map. Do not inherit the generic
# SPRAM 32 MiB stack or use a BitNet/legacy layout for raw signed Q and K.
ifneq ($(SPRAM),1)
$(error MAIN=cactus on vexii_soc needs SPRAM=1)
endif
ifneq ($(MABI),ilp32f)
$(error MAIN=cactus on vexii_soc needs RV32F; set MARCH=rv32imafc_zifencei)
endif
CACTUS_SOC_OPT := $(filter-out ref,$(OPT))
ifeq ($(CACTUS_SOC_OPT),cfu)
ifeq ($(MAIN):$(CACTUS_QK_BATCH),cactus:1)
ifeq ($(filter 128 256 512,$(VLEN)),)
$(error Batched Cactus needs VLEN=128, 256 or 512)
endif
else
ifneq ($(VLEN),128)
$(error The Cactus VpuCfu profile needs VLEN=128)
endif
endif
else ifneq ($(CACTUS_SOC_OPT),simd)
$(error Choose OPT=cfu or OPT=simd for Cactus on vexii_soc)
endif
HEAP_SIZE = 0
STACK_SIZE = 512K
# Apply the same inlining policy to the SoC firmware and benchmarks *after*
# vexii_soc.mk's -fno-inline. The SoC runtime provides its own strlen.
CFLAGS += -DUSE_GP -finline -fno-builtin-strlen
endif
endif

OBJS := $(MICO_SOURCES) $(RISCV_SOURCE) $(wildcard $(EXTRA_SOURCES))
OBJS := $(OBJS:.c=.o)
OBJS := $(OBJS:.S=.o)
OBJS := $(OBJS:.s=.o)
OBJS := $(addprefix $(BUILD)/,$(OBJS))

LLAMA2_BIN ?=

ifneq ("$(LLAMA2_BIN)","")
CFLAGS += -DLLAMA2_BIN=\"$(LLAMA2_BIN)\"
endif

# Needle's .incbin is compiled at link time, including in the standalone tests.
# Re-link even when switching to an older archive or a different kernel flag:
# BUILD isolates the objects, but not the executable named after MAIN.
ifneq ($(filter needle tests/needle_forward_test tests/needle_vexii_test tests/needle_cact_parse_test,$(MAIN)),)
ifneq ($(filter tests/needle_forward_test tests/needle_vexii_test,$(MAIN)),)
NEEDLE_CACT ?= tests/data/needle_tiny.cact
NEEDLE_GOLDEN ?= tests/data/needle_tiny_golden.h
CFLAGS += -DNEEDLE_GOLDEN=\"$(abspath $(NEEDLE_GOLDEN))\"
endif
NEEDLE_CACT ?= ../data/needle/needle3.cact
NEEDLE_CACT_ABS := $(abspath $(or $(wildcard $(NEEDLE_CACT)),$(wildcard ../$(NEEDLE_CACT)),$(NEEDLE_CACT)))
CFLAGS += -DNEEDLE_CACT=\"$(NEEDLE_CACT_ABS)\"
.PHONY: needle-relink
NEEDLE_DEPS := needle-relink needle.c needle_config.h $(NEEDLE_CACT_ABS) $(NEEDLE_GOLDEN)
else ifeq ($(MAIN),tests/cq_matmul_test)
NEEDLE_DEPS := tests/data/cq_golden.h
endif

$(BUILD)/%.o: %.c | $(BUILD)
	@mkdir -p $(dir $@)
	@echo "Compiling Source File ($<)..."
	@$(CC) $(CFLAGS) -c -o $@ $< $(addprefix -I,$(INCLUDES))

$(BUILD)/%.o: %.S | $(BUILD)
	@mkdir -p $(dir $@)
	@echo "Compiling Source File ($<)..."
	@$(CC) $(CFLAGS) -c -o $@ $< $(addprefix -I,$(INCLUDES))

$(PROGRAM).elf: $(OBJS) $(MAIN).c $(NEEDLE_DEPS)
	@mkdir -p $(dir $@)
	@echo "Compiling Flags $(CFLAGS)"
	@echo "Linker Flags $(LDFLAGS)"
	@echo "Linking Executable (main)..."
	@$(CC) $(CFLAGS) -o $@ $(OBJS) $(MAIN).c $(addprefix -I,$(INCLUDES)) $(LDFLAGS)

$(PROGRAM).asm : $(PROGRAM).elf
	@echo "Generating Assembly Code..."
	@$(OBJDUMP) -d $< > $@

$(BUILD):
	@mkdir -p $(dir $@)
	
clean:
	@rm -rf $(BUILD)
	@rm -f *.elf *.asm
	@rm -f tests/*.elf tests/*.asm

debug: CFLAGS += -DDEBUG
debug: recompile

compile: $(PROGRAM).asm

recompile:
	@$(MAKE) clean
	@$(MAKE) compile


run-host: $(PROGRAM).elf
	$(abspath $<)

all: compile

# Track the opt-in Q8 contract across rebuilds. Objects live under BUILD, but
# PROGRAM.elf may not: a second stamp prevents reuse across BUILD directories.
# Keep these rules after the original targets so the default goal is unchanged.
ifeq ($(TARGET),vexii_soc)
BNCFU_BUILD_CONFIG := $(BUILD)/.bncfu_int8_config
BNCFU_ELF_CONFIG := $(PROGRAM).elf.bncfu_config
BNCFU_CONFIG_VALUES = 'BUILD=$(BUILD)' 'OPT=$(OPT)' 'BNCFU_INT8_MATMUL=$(BNCFU_INT8_MATMUL)' 'BNCFU_WITH_Q2=$(BNCFU_WITH_Q2)'

$(BNCFU_BUILD_CONFIG) $(BNCFU_ELF_CONFIG): FORCE_BNCFU_CONFIG
	@mkdir -p $(dir $@)
	@printf '%s\n' $(BNCFU_CONFIG_VALUES) | cmp -s - $@ || printf '%s\n' $(BNCFU_CONFIG_VALUES) > $@

ifneq ($(strip $(OBJS)),)
$(OBJS): $(BNCFU_BUILD_CONFIG)
endif
$(PROGRAM).elf: $(BNCFU_BUILD_CONFIG) $(BNCFU_ELF_CONFIG)
.PHONY: FORCE_BNCFU_CONFIG
FORCE_BNCFU_CONFIG:
endif

.PHONY: clean compile recompile run-host all debug

# Changing vector length changes the LOAD ABI; changing schedule may require
# more vector registers. Never silently link an older CFU kernel from BUILD.
VPU_CFU_DIR := $(MICO_DIR)/targets/vexii_soc/cfu
ifneq ($(filter $(VPU_CFU_DIR)/qmatmul.c,$(RISCV_SOURCE)),)
.PHONY: check-vpu-build
check-vpu-build:
	@mkdir -p "$(BUILD)"
	@profile='$(VLEN):$(VPU_SCHEDULE)'; stamp='$(BUILD)/vpu.profile'; \
	if test -f "$$stamp"; then \
		read -r old < "$$stamp" && test "$$old" = "$$profile" || \
		{ echo 'VLEN/VPU_SCHEDULE changed; select a fresh BUILD' >&2; exit 1; }; \
	else printf '%s\n' "$$profile" > "$$stamp"; fi
$(BUILD)/$(VPU_CFU_DIR)/qmatmul.o: $(VPU_CFU_DIR)/q8_schedule.h $(MICO_DIR)/targets/vexii_soc.mk | check-vpu-build
endif
