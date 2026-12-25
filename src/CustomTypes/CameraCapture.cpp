#include "CustomTypes/CameraCapture.hpp"

#include "assets.hpp"
#include "egl.hpp"
#include "encoder.hpp"
#include "hollywood.hpp"
#include "main.hpp"
#include "shader.hpp"
#include "thread_map.hpp"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/native_window.h>
#include <media/NdkMediaCodec.h>

#include "UnityEngine/AudioSettings.hpp"
#include "UnityEngine/Camera.hpp"
#include "UnityEngine/DepthTextureMode.hpp"
#include "UnityEngine/FilterMode.hpp"
#include "UnityEngine/Matrix4x4.hpp"
#include "UnityEngine/Rect.hpp"
#include "UnityEngine/RenderTextureFormat.hpp"
#include "UnityEngine/RenderTextureReadWrite.hpp"
#include "UnityEngine/StereoTargetEyeMask.hpp"
#include "UnityEngine/TextureWrapMode.hpp"
#include "UnityEngine/Time.hpp"
#include "UnityEngine/Vector3.hpp"

DEFINE_TYPE(Hollywood, CameraCapture);

using namespace UnityEngine;
using namespace Hollywood;

struct SharedData {
    int width;
    int height;
    GLuint texture;
    GLuint buffer;
    AMediaCodec* encoder;
    ANativeWindow* window;
    EGLSurface surface;
    ANativeWindow* failedWindow;

    SharedData(int width, int height, GLuint texture, AMediaCodec* encoder, ANativeWindow* window) :
        width(width),
        height(height),
        texture(texture),
        buffer(0),
        encoder(encoder),
        window(window),
        surface(nullptr),
        failedWindow(nullptr) {}
};

static ThreadMap<SharedData> dataMap;

static void PluginUpdate(int id) {
    auto data = dataMap.get(id);
    if (!data)
        return;

    if (data->window == data->failedWindow)
        return;
    if (!data->surface) {
        data->surface = MakeSurface(data->window);
        if (!data->surface) {
            data->failedWindow = data->window;
            return;
        }
        data->failedWindow = nullptr;
    }
    if (!data->buffer)
        glGenVertexArrays(1, &data->buffer);

    // initialize on render thread
    static Hollywood::Shader gammaShader = {Assets::gamma_vs_glsl, Assets::gamma_fs_glsl};

    EGLState state;
    MakeCurrent(data->surface);

    if (gammaShader.Draw(data->width, data->height, data->texture, data->buffer)) {
        if (!SwapBuffers(data->surface))
            data->surface = nullptr;
    }
}

static void PluginDestroy(int id) {
    auto data = dataMap.get(id);
    if (!data)
        return;

    if (data->surface)
        DestroySurface(data->surface);
    if (data->buffer)
        glDeleteVertexArrays(1, &data->buffer);

    if (data->window)
        ANativeWindow_release(data->window);
    if (data->encoder) {
        AMediaCodec_stop(data->encoder);
        AMediaCodec_delete(data->encoder);
    }

    dataMap.remove(id);
}

static RenderTexture* CreateCameraTexture(int width, int height) {
    auto texture = RenderTexture::New_ctor(width, height, 24, RenderTextureFormat::Default, RenderTextureReadWrite::Default);
    Object::DontDestroyOnLoad(texture);
    texture->wrapMode = TextureWrapMode::Clamp;
    texture->filterMode = FilterMode::Bilinear;
    texture->Create();
    return texture;
}

static Matrix4x4 MatrixTranslate(Vector3 const& vector) {
    Matrix4x4 result;
    result.m00 = 1;
    result.m01 = 0;
    result.m02 = 0;
    result.m03 = vector.x;
    result.m10 = 0;
    result.m11 = 1;
    result.m12 = 0;
    result.m13 = vector.y;
    result.m20 = 0;
    result.m21 = 0;
    result.m22 = 1;
    result.m23 = vector.z;
    result.m30 = 0;
    result.m31 = 0;
    result.m32 = 0;
    result.m33 = 1;
    return result;
}

bool CameraCapture::CanInit() {
    if (!camera)
        Awake();
    if (!camera) {
        logger.error("CameraCapture must have a Camera component");
        return false;
    }
    if (dataId != -1) {
        logger.error("CameraCapture must be stopped before calling Init() or Start()");
        return false;
    }
    return true;
}

bool CameraCapture::CanStart() {
    if (!CanInit())
        return false;
    if (!texture) {
        logger.error("CameraCapture must call Init() before Start()");
        return false;
    }
    return true;
}

void CameraCapture::Awake() {
    camera = GetComponent<Camera*>();

    if (camera && dataId == -1)
        camera->enabled = false;
}

bool CameraCapture::Init(int width, int height, int fps, float fov) {
    if (!CanInit())
        return false;

    logger.info("Making video capture");
    logger.debug("size {}/{} fps {} fov {}", width, height, fps, fov);

    if (texture)
        Object::Destroy(texture);

    texture = CreateCameraTexture(width, height);
    camera->targetTexture = texture;

    camera->stereoTargetEye = StereoTargetEyeMask::None;
    camera->aspect = width / (float) height;
    camera->fieldOfView = fov;
    camera->pixelRect = {0, 0, (float) width, (float) height};
    camera->rect = {0, 0, 1, 1};

    auto forwardMult = Vector3::op_Multiply(Vector3::get_forward(), -49999.5);
    auto mat = Matrix4x4::Ortho(-99999, 99999, -99999, 99999, 0.001, 99999);
    mat = Matrix4x4::op_Multiply(mat, MatrixTranslate(forwardMult));
    mat = Matrix4x4::op_Multiply(mat, camera->worldToCameraMatrix);
    camera->cullingMatrix = mat;

    camera->enabled = false;

    fpsDelta = fps > 0 ? 1 / (double) fps : 0;

    return true;
}

bool CameraCapture::StartEncoder(int bitrate, bool hevc) {
    if (!CanStart())
        return false;
    if (!onOutputUnit) {
        logger.error("CameraCapture must have a valid onOutputUnit to use StartEncoder()");
        return false;
    }

    int width = texture->width;
    int height = texture->height;
    int fps = fpsDelta > 0 ? std::round(1 / fpsDelta) : 0;

    logger.info("Starting video capture to encoder");
    logger.debug("bitrate {} hevc {}", bitrate, hevc);

    encoder = CreateEncoder(width, height, bitrate, fps, hevc ? "video/hevc" : "video/avc");
    if (!encoder)
        return false;

    media_status_t err = AMediaCodec_createInputSurface(encoder, &window);
    if (err != AMEDIA_OK) {
        logger.error("Failed to create input surface: {} ({})", MediaErrorString(err), (int) err);
        AMediaCodec_delete(encoder);
        encoder = nullptr;
        return false;
    }

    err = AMediaCodec_start(encoder);
    if (err != AMEDIA_OK) {
        logger.error("Failed to start encoder: {} ({})", MediaErrorString(err), (int) err);
        AMediaCodec_delete(encoder);
        encoder = nullptr;
        return false;
    }

    stopThread = false;
    thread = std::thread(&EncodeLoop, encoder, onOutputUnit, &stopThread);

    return StartInternal();
}

bool CameraCapture::StartCapture(void* target) {
    if (!CanStart())
        return false;
    if (!target) {
        logger.error("CameraCapture must have a valid target for StartCapture()");
        return false;
    }

    logger.info("Starting video capture to external surface");

    window = (ANativeWindow*) target;
    ANativeWindow_acquire(window);

    return StartInternal();
}

bool CameraCapture::StartInternal() {
    int width = texture->width;
    int height = texture->height;

    int texId = (uintptr_t) texture->GetNativeTexturePtr().m_value;
    dataId = dataMap.add(width, height, texId, encoder, window);

    // bias against skipping frames if target fps is similar enough to unity fps
    startTime = Time::get_time() - fpsDelta / 2;
    fpsChangeOffset = 0;
    frames = 0;

    sampleRate = AudioSettings::get_outputSampleRate();
    startGameTime = currentGameTime = Time::get_time();
    startDspClock = GetDSPClock();

    return true;
}

void CameraCapture::UpdateFPS(int fps) {
    double time = fpsDelta * frames + fpsChangeOffset;
    fpsDelta = fps > 0 ? 1 / (double) fps : 0;
    fpsChangeOffset = time - fpsDelta * frames;
}

void CameraCapture::UpdateFOV(float fov) {
    if (!camera)
        Awake();
    camera->fieldOfView = fov;
}

void CameraCapture::Stop() {
    stopThread = true;
    if (thread.joinable())
        thread.join();

    if (dataId != -1)
        IssuePluginEvent(&PluginDestroy, dataId);

    encoder = nullptr;
    window = nullptr;
    dataId = -1;

    if (camera)
        camera->enabled = false;
}

void CameraCapture::Update() {
    if (!camera || dataId == -1)
        return;

    bool doFrame = true;
    if (fpsDelta > 0 && Time::get_time() < fpsDelta * frames + startTime + fpsChangeOffset)
        doFrame = false;

    // camera->Render horribly breaks the texture, probably because of threading
    camera->enabled = doFrame;
    if (doFrame) {
        frames++;
        IssuePluginEvent(&PluginUpdate, dataId);
    }

    while (syncTimes) {
        currentGameTime = Time::get_time();
        long dspDelta = GetDSPClock() - startDspClock;
        float gameDelta = currentGameTime - startGameTime;
        long gameDeltaInSamples = gameDelta * sampleRate;
        if (gameDeltaInSamples < dspDelta + 1)
            break;
        // game time is too far ahead, pause for audio
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void CameraCapture::OnDestroy() {
    Stop();
    if (camera)
        camera->targetTexture = nullptr;
    if (texture)
        Object::Destroy(texture);
}

float CameraCapture::GetRenderTime() {
    return Time::get_time() - startTime;
}
