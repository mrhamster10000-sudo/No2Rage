#pragma once

#include "mnm/app/quality_analysis.hpp"

#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace mnm {
struct QualityComparisonRow {
    std::string_view metric;
    std::string current;
    std::string previous;
    std::string change;
};

struct HourlyQualityCell {
    unsigned hour = 0;
    QualityStatus status = QualityStatus::InsufficientData;
    std::string status_text;
    std::string loss;
    std::string latency;
};

// UI-neutral presentation derived from the existing quality analysis result.
// Keeps classification naming/formatting testable without Win32/Direct2D.
struct QualityPresentation {
    bool has_samples = false;
    bool history_sufficient = false;
    std::string coverage_text;
    std::string recommendation;
    std::vector<QualityComparisonRow> comparison;
    std::vector<std::string> poor_hours;
    std::vector<std::string> recurring_poor_hours;
    std::array<HourlyQualityCell, 24> hourly{};
};

[[nodiscard]] QualityPresentation build_quality_presentation(const QualityAnalysisResult& result);
}
