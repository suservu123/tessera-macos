#pragma once

#include "frontend.hpp"
#include <cstdint>

namespace d3d12mtl {

void query_stats_init_heap(QueryHeap *qh);
void query_stats_destroy_heap(QueryHeap *qh);
void query_stats_reset_cmdlist(CommandList *cl);
void query_stats_destroy_cmdlist(CommandList *cl);
void query_stats_set_predication(CommandList *cl, Resource *buf, UINT64 offset, D3D12_PREDICATION_OP op);
void query_stats_so_targets(CommandList *cl, UINT start, UINT n, const D3D12_STREAM_OUTPUT_BUFFER_VIEW *views);
void query_stats_begin(CommandList *cl, QueryHeap *qh, D3D12_QUERY_TYPE type, UINT index);
void query_stats_end(CommandList *cl, QueryHeap *qh, D3D12_QUERY_TYPE type, UINT index);
void query_stats_note_draw(CommandList *cl, const PipelineState *pso, uint32_t primitive, UINT count, UINT instances);
void query_stats_note_dispatch(CommandList *cl, const PipelineState *pso, UINT x, UINT y, UINT z);
void query_stats_note_dispatch_mesh(CommandList *cl, const PipelineState *pso, UINT x, UINT y, UINT z);
bool query_stats_resolve(CommandList *cl, QueryHeap *qh, D3D12_QUERY_TYPE type, UINT start, UINT count,
                         d3dmtl_handle *out_buf, uint64_t *out_off, uint64_t *out_bytes);
void query_stats_on_execute(CommandList *cl);
bool query_stats_read_pipeline(QueryHeap *qh, UINT index, D3D12_QUERY_DATA_PIPELINE_STATISTICS1 *out);
bool query_stats_read_so(QueryHeap *qh, UINT index, UINT stream, D3D12_QUERY_DATA_SO_STATISTICS *out);

}
