CC := clang
CFLAGS := -O2 -Wall -Wextra -pthread
LDFLAGS := -framework CoreFoundation
BIN := bin

ALL_TARGETS := \
	$(BIN)/rfm_suite \
	$(BIN)/rfm_deep \
	$(BIN)/rfm_deep2 \
	$(BIN)/rfm_b2_zoom \
	$(BIN)/rfm_b2_discriminate \
	$(BIN)/rfm_duration_vs_act \
	$(BIN)/rfm_multibank_warm \
	$(BIN)/dump_ioreport \
	$(BIN)/slc_evset_full \
	$(BIN)/slc_evset_l2spill \
	$(BIN)/drama_real \
	$(BIN)/probe_hw \
	$(BIN)/test_evict_slc

.PHONY: all clean

all: $(ALL_TARGETS)

$(BIN):
	mkdir -p $(BIN)

$(BIN)/rfm_suite: src/rfm_main.c src/rfm_infra.c src/rfm_stage0.c src/rfm_stage1.c src/rfm_stage2.c src/rfm_stage3.c src/rfm_stage4.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/rfm_main.c src/rfm_infra.c src/rfm_stage0.c src/rfm_stage1.c src/rfm_stage2.c src/rfm_stage3.c src/rfm_stage4.c $(LDFLAGS) -o $@

$(BIN)/rfm_deep: src/rfm_deep.c src/rfm_infra.c src/rfm_stage0.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/rfm_deep.c src/rfm_infra.c src/rfm_stage0.c $(LDFLAGS) -o $@

$(BIN)/rfm_deep2: src/rfm_deep2.c src/rfm_long_collect.c src/rfm_infra.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/rfm_deep2.c src/rfm_long_collect.c src/rfm_infra.c $(LDFLAGS) -o $@

$(BIN)/rfm_b2_zoom: src/rfm_b2_zoom.c src/rfm_long_collect.c src/rfm_infra.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/rfm_b2_zoom.c src/rfm_long_collect.c src/rfm_infra.c $(LDFLAGS) -o $@

$(BIN)/rfm_b2_discriminate: src/rfm_b2_discriminate.c src/rfm_long_collect.c src/rfm_infra.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/rfm_b2_discriminate.c src/rfm_long_collect.c src/rfm_infra.c $(LDFLAGS) -o $@

$(BIN)/rfm_duration_vs_act: src/rfm_duration_vs_act.c src/rfm_long_collect.c src/rfm_infra.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/rfm_duration_vs_act.c src/rfm_long_collect.c src/rfm_infra.c $(LDFLAGS) -o $@

$(BIN)/rfm_multibank_warm: src/rfm_multibank_warm.c src/rfm_long_collect.c src/rfm_infra.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/rfm_multibank_warm.c src/rfm_long_collect.c src/rfm_infra.c $(LDFLAGS) -o $@

$(BIN)/dump_ioreport: src/dump_ioreport.c | $(BIN)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN)/slc_evset_full: src/slc_evset_full.c src/rfm_infra.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/slc_evset_full.c src/rfm_infra.c $(LDFLAGS) -o $@

$(BIN)/slc_evset_l2spill: src/slc_evset_l2spill.c src/rfm_infra.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/slc_evset_l2spill.c src/rfm_infra.c $(LDFLAGS) -o $@

$(BIN)/drama_real: src/drama_real.c | $(BIN)
	$(CC) $(CFLAGS) $< -o $@

$(BIN)/probe_hw: src/probe_hw.c | $(BIN)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN)/test_evict_slc: src/test_evict_slc.c | $(BIN)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

clean:
	rm -rf $(BIN)
