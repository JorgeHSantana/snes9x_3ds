# tests/Makefile — host-side unit tests (no devkitARM required)
CXX      ?= c++
CXXFLAGS := -std=gnu++17 -g -O0 -Wall -Wextra -Werror -MMD -MP \
            -I. -Ivendor -I../source -I../source/Snes9x
BUILDDIR := build

# Production code must never rely on exceptions/RTTI (CODING_STANDARD.md section 9):
# CORE_SRCS objects are compiled with them disabled; test files keep framework defaults.
CORE_CXXFLAGS := $(CXXFLAGS) -fno-rtti -fno-exceptions

# test sources (add new test_*.cpp here)
TEST_SRCS := test_main.cpp test_buffered_log.cpp test_log_spool.cpp test_perf_stats.cpp test_sram_save.cpp test_sram_writer.cpp test_sig_throttle.cpp test_layer_defer.cpp test_vram_dma.cpp test_oam_dma.cpp test_obj_lines.cpp test_m7map_index.cpp test_snap_reader.cpp test_github_send.cpp test_stereo_shadow.cpp test_shadow_auto.cpp test_glow_auto.cpp test_glow_relative.cpp test_idle_skip.cpp test_apu_sleep.cpp test_gpu_pressure.cpp test_gpu_probe.cpp test_occlusion_cull.cpp test_stereo_fog.cpp test_stereo_glow.cpp test_screen_grade.cpp test_oam_change.cpp test_snapshot_workspace.cpp test_menu_help.cpp test_stereo_sig.cpp test_blur_auto.cpp test_stereo_key.cpp test_layer_use.cpp test_ibo_cursor.cpp test_layer_scratch.cpp test_mode7_persp.cpp test_effects_quality.cpp test_log_blackbox.cpp test_stall_watch.cpp test_ibo_identity.cpp test_flush_span.cpp test_scratch_ring.cpp test_eye_profile.cpp test_core_profile.cpp test_cpu_mode.cpp test_bg_fill.cpp test_pmu_profile.cpp test_cover_scissor.cpp \
	test_dir_entries.cpp test_zip_select.cpp test_msu1_flac.cpp test_msu_flow.cpp test_rewind_ring.cpp test_rewind_delta.cpp test_rewind_deltaring.cpp test_msu1_rewind_defer.cpp test_msu1_helpers.cpp test_msu1_lifecycle.cpp test_msu1_registers_data.cpp test_msu1_registers_audio.cpp test_msu1_audio.cpp test_msu_bridge.cpp test_msu_event_matrix.cpp test_msu1_snapshot.cpp test_msu1_lock_hooks.cpp test_msu1_data_bulk.cpp test_msu1_dma_offsets.cpp test_msu_prefetch.cpp test_msu_user_volume.cpp test_msu_ring.cpp test_msu1_audio_prefetch.cpp test_msu_audio_readahead.cpp test_update.cpp
# production sources compiled for host (add msu1.cpp / 3dsmsu.cpp as they appear)
CORE_SRCS := msu1.cpp 3dsmsu.cpp 3dsupdate.cpp

OBJS := $(addprefix $(BUILDDIR)/,$(notdir $(TEST_SRCS:.cpp=.o) $(CORE_SRCS:.cpp=.o)))

VPATH := . ../source ../source/Snes9x

.PHONY: test clean
test: $(BUILDDIR)/run_tests
	./$(BUILDDIR)/run_tests

$(BUILDDIR)/run_tests: $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $(OBJS)

# core objects: exceptions/RTTI disabled (see CORE_CXXFLAGS note above)
$(BUILDDIR)/msu1.o: msu1.cpp | $(BUILDDIR)
	$(CXX) $(CORE_CXXFLAGS) -c -o $@ $<
$(BUILDDIR)/3dsmsu.o: 3dsmsu.cpp | $(BUILDDIR)
	$(CXX) $(CORE_CXXFLAGS) -c -o $@ $<

$(BUILDDIR)/%.o: %.cpp | $(BUILDDIR)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(BUILDDIR):
	mkdir -p $(BUILDDIR)

clean:
	rm -rf $(BUILDDIR)

# auto-generated header dependencies (-MMD): a header edit rebuilds every
# object that includes it — without this, struct layout changes produce
# stale-object crashes that look like memory corruption
-include $(OBJS:.o=.d)
