#pragma once
#include "drawing/ChartDrawing.hpp"
#include "datasources/FlowSeriesBuffer.hpp"

namespace chart {
// Shared per GUI publication, so many drawings cannot each consume the full limit.
struct StudyBudget {
    size_t buckets=2*FlowSeriesBuffer::kMaxBuckets, rows=65536;
};
StudyResult calculateStudy(const Drawing&,const FlowSeriesBuffer::Series*,int64_t timeframe,
                           double visibleRight,int64_t now,StudyBudget&);
}
