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
	$(BIN)/test_evict_slc \
	$(BIN)/detail_row_policy \
	$(BIN)/detail_ref_sync \
	$(BIN)/detail_thermal_trefi \
	$(BIN)/detail_gpu_metal_rfm \
	$(BIN)/detail_hot_39us_rfm \
	$(BIN)/detail_perrow_prac_rfm \
	$(BIN)/detail_multibank_dcs_rfm \
	$(BIN)/detail_extreme_act_cpu \
	$(BIN)/detail_extreme_act_gpu \
	$(BIN)/detail_extreme_cold20k \
	$(BIN)/rfm_ci_probe \
	$(BIN)/detail_slc_evset_perrow_prac \
	$(BIN)/detail_superpage_hash \
	$(BIN)/detail_gpu_cpu_hot_39us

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

$(BIN)/detail_row_policy: src/detail_row_policy.c src/rfm_infra.c src/rfm_stage0.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/detail_row_policy.c src/rfm_infra.c src/rfm_stage0.c $(LDFLAGS) -o $@

$(BIN)/detail_ref_sync: src/detail_ref_sync.c src/rfm_infra.c src/rfm_stage0.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/detail_ref_sync.c src/rfm_infra.c src/rfm_stage0.c $(LDFLAGS) -o $@

$(BIN)/detail_thermal_trefi: src/detail_thermal_trefi.c src/rfm_long_collect.c src/rfm_infra.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/detail_thermal_trefi.c src/rfm_long_collect.c src/rfm_infra.c $(LDFLAGS) -o $@

$(BIN)/detail_gpu_metal_rfm: src/detail_gpu_metal_rfm.m src/rfm_infra.c src/rfm_stage0.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) -fobjc-arc src/detail_gpu_metal_rfm.m src/rfm_infra.c src/rfm_stage0.c -framework Metal -framework Foundation $(LDFLAGS) -o $@

$(BIN)/detail_hot_39us_rfm: src/detail_hot_39us_rfm.c src/rfm_long_collect.c src/rfm_infra.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/detail_hot_39us_rfm.c src/rfm_long_collect.c src/rfm_infra.c $(LDFLAGS) -o $@

$(BIN)/detail_perrow_prac_rfm: src/detail_perrow_prac_rfm.c src/rfm_infra.c src/rfm_stage0.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/detail_perrow_prac_rfm.c src/rfm_infra.c src/rfm_stage0.c $(LDFLAGS) -o $@

$(BIN)/detail_multibank_dcs_rfm: src/detail_multibank_dcs_rfm.c src/rfm_infra.c src/rfm_stage0.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/detail_multibank_dcs_rfm.c src/rfm_infra.c src/rfm_stage0.c $(LDFLAGS) -o $@

$(BIN)/detail_extreme_act_cpu: src/detail_extreme_act_cpu.c src/rfm_long_collect.c src/rfm_infra.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/detail_extreme_act_cpu.c src/rfm_long_collect.c src/rfm_infra.c $(LDFLAGS) -o $@

$(BIN)/detail_extreme_act_gpu: src/detail_extreme_act_gpu.m src/rfm_infra.c src/rfm_stage0.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) -fobjc-arc src/detail_extreme_act_gpu.m src/rfm_infra.c src/rfm_stage0.c -framework Metal -framework Foundation $(LDFLAGS) -o $@

$(BIN)/detail_extreme_cold20k: src/detail_extreme_cold20k.c src/rfm_infra.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/detail_extreme_cold20k.c src/rfm_infra.c $(LDFLAGS) -o $@

$(BIN)/rfm_ci_probe: src/rfm_ci_probe.c src/rfm_ci_collect.c src/rfm_infra.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/rfm_ci_probe.c src/rfm_ci_collect.c src/rfm_infra.c $(LDFLAGS) -o $@

$(BIN)/detail_slc_evset_perrow_prac: src/detail_slc_evset_perrow_prac.c src/rfm_infra.c src/rfm_stage0.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/detail_slc_evset_perrow_prac.c src/rfm_infra.c src/rfm_stage0.c $(LDFLAGS) -o $@

$(BIN)/detail_superpage_hash: src/detail_superpage_hash.c src/rfm_infra.c src/rfm_stage0.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) src/detail_superpage_hash.c src/rfm_infra.c src/rfm_stage0.c $(LDFLAGS) -o $@

$(BIN)/detail_gpu_cpu_hot_39us: src/detail_gpu_cpu_hot_39us.m src/rfm_infra.c src/rfm_stage0.c src/rfm_common.h | $(BIN)
	$(CC) $(CFLAGS) -fobjc-arc src/detail_gpu_cpu_hot_39us.m src/rfm_infra.c src/rfm_stage0.c -framework Metal -framework Foundation $(LDFLAGS) -o $@

clean:
	rm -rf $(BIN)
