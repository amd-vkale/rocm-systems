// MIT License
//
// Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.

// Counters on pass 0, Advanced Thread Trace (ATT) on the last pass.
//
// Mirrors samples/kernel_replay/att_client.cpp for a multi-dispatch range: the tool starts
// both contexts globally, then on each PASS callback swaps which one is locally enabled so
// the final re-execution of the range collects ATT while earlier passes collect SQ_WAVES.

#include "client.hpp"

#include <rocprofiler-sdk/dispatch_counting_service.h>
#include <rocprofiler-sdk/experimental/thread_trace.h>
#include <rocprofiler-sdk/registration.h>

#include <atomic>
#include <cstdint>
#include <vector>

namespace
{
constexpr uint64_t kPasses  = 2;
constexpr uint64_t kAttPass = kPasses - 1;

rocprofiler_context_id_t g_replay_ctx{0};
rocprofiler_context_id_t g_counters_ctx{0};
rocprofiler_context_id_t g_att_ctx{0};

std::atomic<int>  g_configs{0};
std::atomic<int>  g_closes{0};
std::atomic<int>  g_status{ROCPROFILER_RANGE_REPLAY_STATUS_LAST};
std::atomic<int>  g_counter_records{0};
std::atomic<int>  g_att_records{0};
std::atomic<bool> g_in_range{false};
thread_local uint64_t tl_pass = 0;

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
        {
            tl_pass            = data->current_pass;
            const bool counters = data->current_pass != kAttPass;
            fprintf(stderr,
                    "[att] pass %lu / %lu -> %s\n",
                    static_cast<unsigned long>(data->current_pass),
                    static_cast<unsigned long>(data->total_passes),
                    counters ? "counters" : "ATT");
            RR_CHECK((counters ? data->replay_local_start_context_cb
                               : data->replay_local_stop_context_cb)(g_counters_ctx));
            RR_CHECK((counters ? data->replay_local_stop_context_cb
                               : data->replay_local_start_context_cb)(g_att_ctx));
            break;
        }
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
                    rocprofiler_user_data_t*,
                    void*)
{
    if(!g_in_range.load() || dispatch.dispatch_info.workgroup_size.x != kRangeBlockX)
    {
        *config = rocprofiler_counter_config_id_t{.handle = 0};
        return;
    }
    *config = sq_waves_config(dispatch.dispatch_info.agent_id);
}

void
counter_record_cb(rocprofiler_dispatch_counting_service_data_t dispatch,
                  rocprofiler_counter_record_t*,
                  size_t,
                  rocprofiler_user_data_t,
                  void*)
{
    if(g_in_range.load() && dispatch.dispatch_info.workgroup_size.x == kRangeBlockX)
        g_counter_records.fetch_add(1);
}

rocprofiler_thread_trace_control_flags_t
att_dispatch_cb(rocprofiler_agent_id_t,
                rocprofiler_queue_id_t,
                rocprofiler_async_correlation_id_t,
                rocprofiler_kernel_id_t,
                rocprofiler_dispatch_id_t,
                void*,
                rocprofiler_user_data_t*)
{
    // Every dispatch inside the range is fair game once ATT is locally enabled for the pass.
    return g_in_range.load() ? ROCPROFILER_THREAD_TRACE_CONTROL_START_AND_STOP
                             : ROCPROFILER_THREAD_TRACE_CONTROL_NONE;
}

void att_shader_cb(rocprofiler_thread_trace_shader_data_t, rocprofiler_user_data_t)
{
    g_att_records.fetch_add(1);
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

    RR_CHECK(rocprofiler_create_context(&g_att_ctx));
    bool any_att = false;
    for(auto agent : gpu_agents())
    {
        auto parameters = std::vector<rocprofiler_thread_trace_parameter_t>{
            {ROCPROFILER_THREAD_TRACE_PARAMETER_SHADER_ENGINE_MASK, 0x1}};
        any_att |= rocprofiler_configure_dispatch_thread_trace_service(g_att_ctx,
                                                                       agent,
                                                                       parameters.data(),
                                                                       parameters.size(),
                                                                       att_dispatch_cb,
                                                                       att_shader_cb,
                                                                       nullptr) ==
                   ROCPROFILER_STATUS_SUCCESS;
    }
    if(!any_att)
    {
        fprintf(stderr, "ATT unavailable\n");
        return -1;
    }
    RR_CHECK(rocprofiler_start_context(g_att_ctx));
    RR_CHECK(rocprofiler_start_context(g_replay_ctx));
    return 0;
}

void
tool_fini(void*)
{
    // Pass 0 collects counters over the three range dispatches; pass 1 should produce ATT data.
    const auto expected_counters = static_cast<int>(kRangeDispatches);
    fprintf(stderr,
            "[att] configs=%d closes=%d status=%s counter_records=%d expected=%d att_records=%d\n",
            g_configs.load(),
            g_closes.load(),
            status_name(static_cast<rocprofiler_range_replay_status_t>(g_status.load())),
            g_counter_records.load(),
            expected_counters,
            g_att_records.load());

    const bool ok = g_configs.load() == 1 && g_closes.load() == 1 &&
                    g_status.load() == ROCPROFILER_RANGE_REPLAY_STATUS_REPLAYED &&
                    g_counter_records.load() == expected_counters && g_att_records.load() > 0;
    if(!ok)
    {
        fprintf(stderr, "[att] FAIL\n");
        std::abort();
    }
}
}  // namespace

extern "C" rocprofiler_tool_configure_result_t*
rocprofiler_configure(uint32_t, const char*, uint32_t priority, rocprofiler_client_id_t* id)
{
    if(priority > 0) return nullptr;
    id->name        = "range-replay-att";
    static auto cfg = rocprofiler_tool_configure_result_t{
        sizeof(rocprofiler_tool_configure_result_t), &tool_init, &tool_fini, nullptr};
    return &cfg;
}
