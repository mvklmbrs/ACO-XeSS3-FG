#include "camera_math.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace aco
{
bool InvertMatrix4x4(const float in[16], float out[16])
{
    double aug[4][8]{};
    for (int r = 0; r < 4; ++r)
    {
        for (int c = 0; c < 4; ++c)
        {
            const double value = static_cast<double>(in[r * 4 + c]);
            if (!std::isfinite(value))
                return false;
            aug[r][c] = value;
            aug[r][c + 4] = (r == c) ? 1.0 : 0.0;
        }
    }

    for (int col = 0; col < 4; ++col)
    {
        int pivotRow = col;
        double maxAbs = std::abs(aug[col][col]);
        for (int r = col + 1; r < 4; ++r)
        {
            const double candidate = std::abs(aug[r][col]);
            if (candidate > maxAbs)
            {
                maxAbs = candidate;
                pivotRow = r;
            }
        }
        if (maxAbs < 1e-12)
            return false;

        if (pivotRow != col)
        {
            for (int c = 0; c < 8; ++c)
                std::swap(aug[col][c], aug[pivotRow][c]);
        }

        const double invPivot = 1.0 / aug[col][col];
        for (int c = 0; c < 8; ++c)
            aug[col][c] *= invPivot;

        for (int r = 0; r < 4; ++r)
        {
            if (r == col)
                continue;
            const double factor = aug[r][col];
            if (factor == 0.0)
                continue;
            for (int c = 0; c < 8; ++c)
                aug[r][c] -= factor * aug[col][c];
        }
    }

    for (int r = 0; r < 4; ++r)
    {
        for (int c = 0; c < 4; ++c)
        {
            const float value = static_cast<float>(aug[r][c + 4]);
            if (!std::isfinite(value))
                return false;
            out[r * 4 + c] = value;
        }
    }
    return true;
}

void TransposeMatrix4x4(const float in[16], float out[16])
{
    float temp[16]{};
    for (int r = 0; r < 4; ++r)
    {
        for (int c = 0; c < 4; ++c)
            temp[c * 4 + r] = in[r * 4 + c];
    }
    std::copy(temp, temp + 16, out);
}

void MultiplyMatrix4x4(const float a[16], const float b[16], float out[16])
{
    float temp[16]{};
    for (int r = 0; r < 4; ++r)
    {
        for (int c = 0; c < 4; ++c)
        {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k)
                sum += static_cast<double>(a[r * 4 + k]) * static_cast<double>(b[k * 4 + c]);
            temp[r * 4 + c] = static_cast<float>(sum);
        }
    }
    std::copy(temp, temp + 16, out);
}

float ComputeFarThreshold(const float maxViewDepthParams[4])
{
    const float denom = maxViewDepthParams[2] - maxViewDepthParams[3];
    if (!std::isfinite(denom) || std::abs(denom) <= 1e-8f)
        return std::numeric_limits<float>::max();
    return (maxViewDepthParams[0] - maxViewDepthParams[1]) / denom;
}

CameraMatrices ExtractCameraMatrices(
    const float viewToWorld[16],
    const float clipXYZToViewPos[16],
    float projection22,
    float projection23,
    float projection32)
{
    CameraMatrices result{};

    float worldToViewCol[16]{};
    float viewToClipCol[16]{};
    if (!InvertMatrix4x4(viewToWorld, worldToViewCol) ||
        !InvertMatrix4x4(clipXYZToViewPos, viewToClipCol))
    {
        return result;
    }

    // Odyssey shaders use row_major matrices with column-vector mul(M, v).
    // DirectXMath / XeSS-FG expect row-major matrices with row-vector (v * M), i.e. transposed.
    TransposeMatrix4x4(worldToViewCol, result.viewMatrix);

    float projRaw[16]{};
    TransposeMatrix4x4(viewToClipCol, projRaw);
    result.rawProjJitterX = projRaw[8];  // row 2, col 0
    result.rawProjJitterY = projRaw[9];  // row 2, col 1

    std::copy(projRaw, projRaw + 16, result.projectionMatrix);
    result.projectionMatrix[8] = 0.0f;
    result.projectionMatrix[9] = 0.0f;

    // Use the reconstructed projectionMatrix terms (from clipXYZToViewPos in cb2) as the
    // authoritative depth projection. In AC Odyssey, cb2 is Reversed-Z (z_ndc: 1=near, 0=far)
    // whereas cb6 stores Standard-Z (z_std = 1 - z_rev -> P22_rev = P23 - P22_std, P32_rev = -P32_std).
    result.projP22 = result.projectionMatrix[10];
    result.projP23 = result.projectionMatrix[11];
    result.projP32 = result.projectionMatrix[14];

    const float directResidual = std::max({
        std::abs(result.projP22 - projection22),
        std::abs(result.projP23 - projection23),
        std::abs(result.projP32 - projection32),
    });

    const float flippedP22 = projection23 - projection22;
    const float flippedP32 = -projection32;
    const float flippedResidual = std::max({
        std::abs(result.projP22 - flippedP22),
        std::abs(result.projP23 - projection23),
        std::abs(result.projP32 - flippedP32),
    });

    if (flippedResidual < directResidual)
    {
        result.projectionResidual = flippedResidual;
        result.cb6DepthPolarityFlipped = true;
    }
    else
    {
        result.projectionResidual = directResidual;
        result.cb6DepthPolarityFlipped = false;
    }

    auto evalDeviceDepth = [&](float d) -> float {
        const float denom = result.projP23 * d;
        if (std::abs(denom) < 1e-8f)
            return 0.0f;
        return std::clamp((result.projP22 * d - result.projP32) / denom, 0.0f, 1.0f);
    };
    result.sampleDepthNear = evalDeviceDepth(0.2f);
    result.sampleDepthFar = evalDeviceDepth(500.0f);
    const float depthSpan = std::abs(result.sampleDepthNear - result.sampleDepthFar);
    const bool nonDegenerateProj =
        std::isfinite(result.projectionResidual) &&
        std::abs(result.projP23) >= 1e-6f &&
        std::abs(result.projectionMatrix[0]) >= 1e-4f &&
        std::abs(result.projectionMatrix[5]) >= 1e-4f &&
        depthSpan >= 1e-3f;
    result.nativeDepthInverted = (result.sampleDepthNear > result.sampleDepthFar);
    result.valid = nonDegenerateProj;
    return result;
}
} // namespace aco
