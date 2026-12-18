// MIT License
//
// Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.

// Counters on passes 0..N-2, PC sampling on the last pass.
//
// Uses the same localized context toggles as the kernel-replay sample of the same name
// (replay_local_start/stop_context_cb). Pass 0 is the application's own run and has no PASS
// callback, so counters stay globally started for it; each PASS callback then either keeps
// counters or swaps to PC sampling for the final re-execution.
//
// PC sampling is agent-wide and may not honor localized overrides on every platform (see the
// kernel-replay sample note). The ctest for this sample is gated the same way.

#include "client.hpp"

#include <rocprofiler-sdk/buffer.h>
#include <rocprofiler-sdk/dispatch_counting_service.h>
#include <rocprofiler-sdk/internal_threading.h>
#include <rocprofiler-sdk/pc_sampling.h>
#include <rocprofiler-sdk/registration.h>

#include <atomic>
#include <cstdint>
#include <vector>

namespace
{
constexpr uint64_t kPasses  = 4;
constexpr uint64_t kPcsPass = kPasses - 1;

rocprofiler_context_id_t g_replay_ctx{0};
rocprofiler_context_id_t g_counters_ctx{0};
rocprofiler_context_id_t g_pcs_ctx{0};
rocprofiler_buffer_id_t  g_pcs_buffer{0};

std::atomic<int> g_configs{0};
std::atomic<int> g_closes{0};
std::atomic<int> g_status{ROCPROFILER_RANGE_REPLAY_STATUS_LAST};
std::atomic<int> g_counter_records{0};
std::atomic<int> g_pcs_samples{0};
std::atomic<int> g_records_by_pass[kPasses] = {};
thread_local uint64_t tl_pass              = 0;
bool                  g_pcs_available      = false;
std::atomic<bool>     g_in_range{false};

uint64_t pass_count(uint64_t, rocprofiler_user_data_t) { return kPasses; }

void
range_replay_cb(rocprofiler_callback_tracing_record_t record, rocprofiler_user_data_t*, void*)
{
    if(record.kind != ROCPROFILER_CALLBACK_TRACING_RANGE_REPLAY) return;

    auto* data = static_cast<rocprofiler_callback_tracing_range_replay_data_t*>(record.payload);
    if(data == nullptr || data->range_id != kRangeId) return;
    if(record.phase != ROCPROFILER_CALLBACK_PHASE_ENTER) return;

    switch(record.operation)
    {
        case ROCPROFILER_RANGE_REPLAY_CONFIG:
            data->pass_count_cb = pass_count;
            tl_pass             = 0;
            g_in_range.store(true);
            g_configs.fetch_add(1);
            break;
        case ROCPROFILER_RANGE_REPLAY_PASS:
            tl_pass = data->current_pass;
            fprintf(stderr,
                    "[counters-then-pcs] pass %lu / %lu -> %s\n",
                    static_cast<unsigned long>(data->current_pass),
                    static_cast<unsigned long>(data->total_passes),
                    data->current_pass == kPcsPass ? "pc-sampling" : "counters");
            if(data->current_pass == kPcsPass)
            {
                if(g_counters_ctx.handle != 0 && data->replay_local_stop_context_cb)
                    RR_CHECK(data->replay_local_stop_context_cb(g_counters_ctx));
                if(g_pcs_available && data->replay_local_start_context_cb)
                    RR_CHECK(data->replay_local_start_context_cb(g_pcs_ctx));
            }
            else if(g_pcs_available && data->replay_local_stop_context_cb)
            {
                RR_CHECK(data->replay_local_stop_context_cb(g_pcs_ctx));
            }
            break;
        case ROCPROFILER_RANGE_REPLAY_CLOSE:
            g_in_range.store(false);
            g_closes.fetch_add(1);
            g_status.store(data->status);
            break;
        default: break;
    }
}

void
counter_dispatch_cb(rocprofiler_dispatch_counting_service_data_t dispatch,
                    rocprofiler_counter_config_id_t*             config,
                    rocprofiler_user_data_t*                     user_data,
                    void*)
{
    if(!g_in_range.load() || dispatch.dispatch_info.workgroup_size.x != kRangeBlockX) return;
    user_data->value = tl_pass + 1;
    *config          = sq_waves_config(dispatch.dispatch_info.agent_id);
}

void
counter_record_cb(rocprofiler_dispatch_counting_service_data_t,
                  rocprofiler_counter_record_t*,
                  size_t,
                  rocprofiler_user_data_t user_data,
                  void*)
{
    if(user_data.value == 0 || user_data.value > kPasses) return;
    g_counter_records.fetch_add(1);
    g_records_by_pass[user_data.value - 1].fetch_add(1);
}

void
pcs_buffer_cb(rocprofiler_context_id_t,
              rocprofiler_buffer_id_t,
              rocprofiler_record_header_t** headers,
              size_t                        num_headers,
              void*,
              uint64_t)
{
    for(size_t i = 0; i < num_headers; ++i)
    {
        auto* h = headers[i];
        if(h && h->category == ROCPROFILER_BUFFER_CATEGORY_PC_SAMPLING) g_pcs_samples.fetch_add(1);
    }
}

bool
configure_pcs()
{
    RR_CHECK(rocprofiler_create_context(&g_pcs_ctx));
    RR_CHECK(rocprofiler_create_buffer(g_pcs_ctx,
                                       8192,
                                       2048,
                                       ROCPROFILER_BUFFER_POLICY_LOSSLESS,
                                       pcs_buffer_cb,
                                       nullptr,
                                       &g_pcs_buffer));
    rocprofiler_callback_thread_t thread{};
    RR_CHECK(rocprofiler_create_callback_thread(&thread));
    RR_CHECK(rocprofiler_assign_callback_thread(g_pcs_buffer, thread));

    bool any = false;
    for(auto id : gpu_agents())
    {
        std::vector<rocprofiler_pc_sampling_configuration_t> configs{};
        auto qst = rocprofiler_query_pc_sampling_agent_configurations(
            id,
            [](const rocprofiler_pc_sampling_configuration_t* cfgs, size_t n, void* ud) {
                auto* v = static_cast<std::vector<rocprofiler_pc_sampling_configuration_t>*>(ud);
                v->insert(v->end(), cfgs, cfgs + n);
                return ROCPROFILER_STATUS_SUCCESS;
            },
            &configs);
        if(qst != ROCPROFILER_STATUS_SUCCESS || configs.empty()) continue;
        const auto& cfg = configs.front();
        auto        st  = rocprofiler_configure_pc_sampling_service(
            g_pcs_ctx, id, cfg.method, cfg.unit, cfg.min_interval, g_pcs_buffer, 0);
        if(st == ROCPROFILER_STATUS_SUCCESS) any = true;
    }
    if(any) RR_CHECK(rocprofiler_start_context(g_pcs_ctx));
    return any;
}

int
tool_init(rocprofiler_client_finalize_t, void*)
{
    RR_CHECK(rocprofiler_create_context(&g_replay_ctx));
    RR_CHECK(rocprofiler_configure_callback_tracing_service(
        g_replay_ctx, ROCPROFILER_CALLBACK_TRACING_RANGE_REPLAY, nullptr, 0, range_replay_cb, nullptr));

    RR_CHECK(rocprofiler_create_context(&g_counters_ctx));
    RR_CHECK(rocprofiler_configure_callback_dispatch_counting_service(
        g_counters_ctx, counter_dispatch_cb, nullptr, counter_record_cb, nullptr));
    RR_CHECK(rocprofiler_start_context(g_counters_ctx));

    g_pcs_available = configure_pcs();
    if(!g_pcs_available) fprintf(stderr, "PC sampling unavailable\n");

    RR_CHECK(rocprofiler_start_context(g_replay_ctx));
    return 0;
}

void
tool_fini(void*)
{
    if(g_pcs_buffer.handle != 0) rocprofiler_flush_buffer(g_pcs_buffer);

    // Passes 0..N-2 collect counters over the range's three dispatches each.
    const auto expected_counter_passes = static_cast<int>(kPcsPass);
    const auto expected_records =
        expected_counter_passes * static_cast<int>(kRangeDispatches);

    fprintf(stderr,
            "[counters-then-pcs] configs=%d closes=%d status=%s counter_records=%d expected=%d "
            "pcs_samples=%d\n",
            g_configs.load(),
            g_closes.load(),
            status_name(static_cast<rocprofiler_range_replay_status_t>(g_status.load())),
            g_counter_records.load(),
            expected_records,
            g_pcs_samples.load());

    for(uint64_t pass = 0; pass < kPcsPass; ++pass)
    {
        fprintf(stderr,
                "[counters-then-pcs] pass %lu counter_records=%d expected=%lu\n",
                static_cast<unsigned long>(pass),
                g_records_by_pass[pass].load(),
                static_cast<unsigned long>(kRangeDispatches));
    }

    bool ok = g_configs.load() == 1 && g_closes.load() == 1 &&
              g_status.load() == ROCPROFILER_RANGE_REPLAY_STATUS_REPLAYED &&
              g_counter_records.load() == expected_records;
    // PCS is stochastic: zero samples is possible even when the last pass ran.
    if(!ok)
    {
        fprintf(stderr, "[counters-then-pcs] FAIL\n");
        std::abort();
    }
}
}  // namespace

extern "C" rocprofiler_tool_configure_result_t*
rocprofiler_configure(uint32_t, const char*, uint32_t priority, rocprofiler_client_id_t* id)
{
    if(priority > 0) return nullptr;
    id->name        = "range-replay-counters-then-pc-sampling";
    static auto cfg = rocprofiler_tool_configure_result_t{
        sizeof(rocprofiler_tool_configure_result_t), &tool_init, &tool_fini, nullptr};
    return &cfg;
}
