// MIT License
//
// Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.

#pragma once

#include "range.hpp"

#include <rocprofiler-sdk/agent.h>
#include <rocprofiler-sdk/counters.h>
#include <rocprofiler-sdk/experimental/range_replay.h>
#include <rocprofiler-sdk/fwd.h>
#include <rocprofiler-sdk/rocprofiler.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define RR_CHECK(call)                                                                             \
    do                                                                                             \
    {                                                                                              \
        rocprofiler_status_t _s = (call);                                                          \
        if(_s != ROCPROFILER_STATUS_SUCCESS)                                                       \
        {                                                                                          \
            fprintf(stderr,                                                                        \
                    "[range-replay] %s failed: %s\n",                                              \
                    #call,                                                                         \
                    rocprofiler_get_status_string(_s));                                            \
            std::abort();                                                                          \
        }                                                                                          \
    } while(0)

inline const char*
status_name(rocprofiler_range_replay_status_t status)
{
    switch(status)
    {
        case ROCPROFILER_RANGE_REPLAY_STATUS_REPLAYED: return "REPLAYED";
        case ROCPROFILER_RANGE_REPLAY_STATUS_NO_DISPATCH: return "NO_DISPATCH";
        case ROCPROFILER_RANGE_REPLAY_STATUS_NO_PASS_COUNT: return "NO_PASS_COUNT";
        case ROCPROFILER_RANGE_REPLAY_STATUS_MEMORY_COPY_IN_RANGE: return "MEMORY_COPY_IN_RANGE";
        case ROCPROFILER_RANGE_REPLAY_STATUS_CONCURRENT_DISPATCH: return "CONCURRENT_DISPATCH";
        case ROCPROFILER_RANGE_REPLAY_STATUS_FENCE_TIMEOUT: return "FENCE_TIMEOUT";
        case ROCPROFILER_RANGE_REPLAY_STATUS_SNAPSHOT_FAILED: return "SNAPSHOT_FAILED";
        case ROCPROFILER_RANGE_REPLAY_STATUS_ALLOCATION_CHANGED_IN_RANGE:
            return "ALLOCATION_CHANGED_IN_RANGE";
        case ROCPROFILER_RANGE_REPLAY_STATUS_UNSUPPORTED_QUEUE_PATH:
            return "UNSUPPORTED_QUEUE_PATH";
        case ROCPROFILER_RANGE_REPLAY_STATUS_CODE_OBJECT_CHANGED_IN_RANGE:
            return "CODE_OBJECT_CHANGED_IN_RANGE";
        case ROCPROFILER_RANGE_REPLAY_STATUS_HOST_JMP_NOT_SET: return "HOST_JMP_NOT_SET";
        case ROCPROFILER_RANGE_REPLAY_STATUS_LAST: break;
    }
    return "<unknown>";
}

inline std::vector<rocprofiler_agent_id_t>
gpu_agents()
{
    std::vector<rocprofiler_agent_id_t> agents{};
    RR_CHECK(rocprofiler_query_available_agents(
        ROCPROFILER_AGENT_INFO_VERSION_0,
        [](rocprofiler_agent_version_t, const void** _agents, size_t n, void* data) {
            auto* out = static_cast<std::vector<rocprofiler_agent_id_t>*>(data);
            for(size_t i = 0; i < n; ++i)
            {
                auto* agent = static_cast<const rocprofiler_agent_v0_t*>(_agents[i]);
                if(agent->type == ROCPROFILER_AGENT_TYPE_GPU) out->push_back(agent->id);
            }
            return ROCPROFILER_STATUS_SUCCESS;
        },
        sizeof(rocprofiler_agent_v0_t),
        &agents));
    return agents;
}

inline rocprofiler_counter_config_id_t
sq_waves_config(rocprofiler_agent_id_t agent)
{
    static std::mutex                                                    mutex{};
    static std::unordered_map<uint64_t, rocprofiler_counter_config_id_t> cache{};
    {
        std::lock_guard<std::mutex> lock{mutex};
        if(auto it = cache.find(agent.handle); it != cache.end()) return it->second;
    }

    std::vector<rocprofiler_counter_id_t> all{};
    RR_CHECK(rocprofiler_iterate_agent_supported_counters(
        agent,
        [](rocprofiler_agent_id_t, rocprofiler_counter_id_t* cs, size_t n, void* ud) {
            auto* v = static_cast<std::vector<rocprofiler_counter_id_t>*>(ud);
            v->insert(v->end(), cs, cs + n);
            return ROCPROFILER_STATUS_SUCCESS;
        },
        &all));

    std::vector<rocprofiler_counter_id_t> want{};
    for(auto id : all)
    {
        rocprofiler_counter_info_v0_t info{};
        RR_CHECK(rocprofiler_query_counter_info(id, ROCPROFILER_COUNTER_INFO_VERSION_0, &info));
        if(info.name && std::string{info.name} == "SQ_WAVES") want.push_back(id);
    }
    if(want.empty())
    {
        fprintf(stderr, "[range-replay] SQ_WAVES is not available on this agent\n");
        std::abort();
    }

    rocprofiler_counter_config_id_t cfg{.handle = 0};
    RR_CHECK(rocprofiler_create_counter_config(agent, want.data(), want.size(), &cfg));
    {
        std::lock_guard<std::mutex> lock{mutex};
        cache.emplace(agent.handle, cfg);
    }
    return cfg;
}
