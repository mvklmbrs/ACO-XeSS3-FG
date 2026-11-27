#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>

#include "camera_math.h"

namespace
{
bool CheckNear(float a, float b, float tol, const char* label)
{
    const float diff = std::abs(a - b);
    if (diff > tol)
    {
        std::cerr << "FAIL " << label << ": got=" << a << " expected=" << b << " diff=" << diff << '\n';
        return false;
    }
    return true;
}

bool TestInvertMatrix()
{
    const float m[16] = {
        2.0f,  1.0f,  0.0f,  3.0f,
        0.0f,  1.5f, -1.0f,  2.0f,
       -1.0f,  0.5f,  3.0f, -4.0f,
        0.0f,  0.0f,  0.0f,  1.0f,
    };
    float inv[16]{};
    if (!aco::InvertMatrix4x4(m, inv))
    {
        std::cerr << "FAIL InvertMatrix4x4 returned false\n";
        return false;
    }
    float prod[16]{};
    aco::MultiplyMatrix4x4(m, inv, prod);
    float maxErr = 0.0f;
    for (int r = 0; r < 4; ++r)
    {
        for (int c = 0; c < 4; ++c)
        {
            const float expected = (r == c) ? 1.0f : 0.0f;
            maxErr = std::max(maxErr, std::abs(prod[r * 4 + c] - expected));
        }
    }
    std::cout << "matrix-invert-max-err=" << maxErr << '\n';
    return maxErr < 1e-5f;
}

bool TestOdysseyStandardRhCamera()
{
    const float angle = 0.45f;
    const float cs = std::cos(angle);
    const float sn = std::sin(angle);
    const float viewDx[16] = {
         cs,  0.0f, -sn,  0.0f,
         0.0f, 1.0f,  0.0f, 0.0f,
         sn,  0.0f,  cs,  0.0f,
        12.5f, -3.25f, -80.0f, 1.0f,
    };
    float viewCol[16]{};
    aco::TransposeMatrix4x4(viewDx, viewCol);
    float viewToWorld[16]{};
    if (!aco::InvertMatrix4x4(viewCol, viewToWorld))
        return false;

    constexpr float zNear = 0.1f;
    constexpr float zFar = 1200.0f;
    constexpr float p22 = zFar / (zNear - zFar);           // -1.0000833
    constexpr float p23 = -1.0f;
    constexpr float p32 = (zNear * zFar) / (zNear - zFar); // -0.10000834
    constexpr float fovScaleY = 1.7320508f;
    constexpr float fovScaleX = fovScaleY / (16.0f / 9.0f);
    constexpr float jxNdc = 0.375f * 2.0f / 1920.0f;
    constexpr float jyNdc = -0.25f * 2.0f / 1080.0f;

    const float projJitteredDx[16] = {
        fovScaleX, 0.0f,      0.0f, 0.0f,
        0.0f,      fovScaleY, 0.0f, 0.0f,
        jxNdc,     jyNdc,     p22,  p23,
        0.0f,      0.0f,      p32,  0.0f,
    };
    float projCol[16]{};
    aco::TransposeMatrix4x4(projJitteredDx, projCol);
    float clipXYZToViewPos[16]{};
    if (!aco::InvertMatrix4x4(projCol, clipXYZToViewPos))
        return false;

    const aco::CameraMatrices cam =
        aco::ExtractCameraMatrices(viewToWorld, clipXYZToViewPos, p22, p23, p32);
    if (!cam.valid)
    {
        std::cerr << "FAIL ExtractCameraMatrices invalid\n";
        return false;
    }

    bool ok = true;
    ok &= !cam.nativeDepthInverted;
    ok &= !cam.cb6DepthPolarityFlipped;
    ok &= (cam.sampleDepthNear < cam.sampleDepthFar);
    ok &= CheckNear(cam.projectionResidual, 0.0f, 1e-5f, "projectionResidual");
    ok &= CheckNear(cam.rawProjJitterX, jxNdc, 1e-6f, "rawProjJitterX");
    ok &= CheckNear(cam.rawProjJitterY, jyNdc, 1e-6f, "rawProjJitterY");
    ok &= CheckNear(cam.projectionMatrix[8], 0.0f, 1e-7f, "unjitteredP20");
    ok &= CheckNear(cam.projectionMatrix[9], 0.0f, 1e-7f, "unjitteredP21");

    float maxViewErr = 0.0f;
    for (int i = 0; i < 16; ++i)
        maxViewErr = std::max(maxViewErr, std::abs(cam.viewMatrix[i] - viewDx[i]));
    ok &= (maxViewErr < 1e-4f);

    float projUnjitteredExpected[16]{};
    std::copy(projJitteredDx, projJitteredDx + 16, projUnjitteredExpected);
    projUnjitteredExpected[8] = 0.0f;
    projUnjitteredExpected[9] = 0.0f;
    float maxProjErr = 0.0f;
    for (int i = 0; i < 16; ++i)
        maxProjErr = std::max(maxProjErr, std::abs(cam.projectionMatrix[i] - projUnjitteredExpected[i]));
    ok &= (maxProjErr < 1e-4f);

    std::cout << "standard-rh nativeDepthInverted=" << (cam.nativeDepthInverted ? 1 : 0)
              << " sampleNear=" << cam.sampleDepthNear
              << " sampleFar=" << cam.sampleDepthFar
              << " projResidual=" << cam.projectionResidual
              << " maxViewErr=" << maxViewErr
              << " maxProjErr=" << maxProjErr << '\n';
    return ok;
}

bool TestLiveOdysseyReversedZWithStandardCb6()
{
    // Mirrors exact live AC Odyssey capture from ACOdysseyXeSS3.log:
    // cb2 clipXYZToViewPos is Reversed-Z (z=1 at near=0.1m, z=0 at far=1200m),
    // while cb6 stores Standard-Z P22=-1.0000833, P23=-1.0, P32=-0.10000834.
    constexpr float zNear = 0.1f;
    constexpr float zFar = 1200.0f;
    constexpr float revP22 = -zNear / (zNear - zFar);            // +0.00008334
    constexpr float revP23 = -1.0f;
    constexpr float revP32 = -(zNear * zFar) / (zNear - zFar);   // +0.10000834

    constexpr float cb6P22 = zFar / (zNear - zFar);              // -1.0000833
    constexpr float cb6P23 = -1.0f;
    constexpr float cb6P32 = (zNear * zFar) / (zNear - zFar);    // -0.10000834

    const float identity[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1,
    };
    const float projRevDx[16] = {
        1.368430f, 0.0f,      0.0f,   0.0f,
        0.0f,      2.432765f, 0.0f,   0.0f,
        0.0f,      0.0f,      revP22, revP23,
        0.0f,      0.0f,      revP32, 0.0f,
    };
    float projCol[16]{};
    aco::TransposeMatrix4x4(projRevDx, projCol);
    float clipXYZToViewPos[16]{};
    if (!aco::InvertMatrix4x4(projCol, clipXYZToViewPos))
        return false;

    const aco::CameraMatrices cam =
        aco::ExtractCameraMatrices(identity, clipXYZToViewPos, cb6P22, cb6P23, cb6P32);

    bool ok = cam.valid;
    ok &= cam.nativeDepthInverted;
    ok &= cam.cb6DepthPolarityFlipped;
    ok &= CheckNear(cam.projectionResidual, 0.0f, 1e-5f, "liveOdysseyProjResidual");
    ok &= CheckNear(cam.sampleDepthNear, 0.4999583f, 1e-4f, "liveOdysseyNearDepth");
    ok &= CheckNear(cam.sampleDepthFar, 0.0001167f, 1e-4f, "liveOdysseyFarDepth");
    ok &= CheckNear(cam.projP22, revP22, 1e-6f, "liveOdysseyProjP22");
    ok &= CheckNear(cam.projP32, revP32, 1e-6f, "liveOdysseyProjP32");

    std::cout << "odyssey-reversed-z nativeDepthInverted=" << (cam.nativeDepthInverted ? 1 : 0)
              << " cb6Flipped=" << (cam.cb6DepthPolarityFlipped ? 1 : 0)
              << " sampleNear=" << cam.sampleDepthNear
              << " sampleFar=" << cam.sampleDepthFar
              << " projResidual=" << cam.projectionResidual << '\n';
    return ok;
}

bool TestDegenerateTransitionProjectionRejected()
{
    const float identity[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1,
    };
    const float zeros[16]{};
    const aco::CameraMatrices zeroCam =
        aco::ExtractCameraMatrices(identity, zeros, -1.0000833f, -1.0f, -0.10000834f);
    const aco::CameraMatrices idCam =
        aco::ExtractCameraMatrices(identity, identity, -1.0000833f, -1.0f, -0.10000834f);
    return !zeroCam.valid && !idCam.valid;
}
} // namespace

int main()
{
    if (!TestInvertMatrix() ||
        !TestOdysseyStandardRhCamera() ||
        !TestLiveOdysseyReversedZWithStandardCb6() ||
        !TestDegenerateTransitionProjectionRejected())
    {
        std::cerr << "camera-math-test FAILED\n";
        return 1;
    }
    std::cout << "camera-math-test PASSED\n";
    return 0;
}
