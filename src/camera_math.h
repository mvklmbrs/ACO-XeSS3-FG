#pragma once

namespace aco
{
struct CameraMatrices
{
    // Row-major DirectXMath convention (row-vector v * M), unjittered.
    float viewMatrix[16]{};
    float projectionMatrix[16]{};

    // Original projection[2][0] and [2][1] before zeroing jitter.
    float rawProjJitterX{};
    float rawProjJitterY{};

    // Depth projection terms taken directly from reconstructed projectionMatrix
    // (row 2 col 2, row 2 col 3, row 3 col 2), guaranteed aligned with projectionMatrix.
    float projP22{};
    float projP23{};
    float projP32{};

    // Min residual between reconstructed projectionMatrix and cb6 (direct or Z-flipped).
    float projectionResidual{};
    bool cb6DepthPolarityFlipped{};

    // Diagnostic device depth evaluations at linear distances 0.2m and 500.0m
    // computed from the reconstructed projectionMatrix.
    float sampleDepthNear{};
    float sampleDepthFar{};
    bool nativeDepthInverted{};
    bool valid{};
};

bool InvertMatrix4x4(const float in[16], float out[16]);
void TransposeMatrix4x4(const float in[16], float out[16]);
void MultiplyMatrix4x4(const float a[16], const float b[16], float out[16]);

float ComputeFarThreshold(const float maxViewDepthParams[4]);

CameraMatrices ExtractCameraMatrices(
    const float viewToWorld[16],
    const float clipXYZToViewPos[16],
    float projection22,
    float projection23,
    float projection32);
} // namespace aco
