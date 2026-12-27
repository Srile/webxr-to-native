#include <chrono>
#include "xr/openxr_device.h"
#include "core/log.h"
#include "gl/egl.h"
#include "gl/binding_guard.h"
#ifdef __ANDROID__
#include <android_native_app_glue.h>
#endif
#include <cmath>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <thread>

namespace host {
// Frames a BindingGuard stays on after the runtime last changed a binding (a swapchain has 3-4 images, each set up
// on its first use).
static constexpr int kBindGuardFrames = 16;

// XR_KHR_convert_timespec_time without XR_USE_TIMESPEC (openxr_platform.h is included by the header, shared with
// the window hosts' implementations): its one entry point this file uses.
static const char* kTimespecExt = "XR_KHR_convert_timespec_time";
typedef XrResult(XRAPI_PTR* PfnTimeToTimespec)(XrInstance, XrTime, struct timespec*);

const char* xrResultName(XrInstance inst, XrResult r) {
  static char buf[XR_MAX_RESULT_STRING_SIZE];
  if (inst && XR_SUCCEEDED(xrResultToString(inst, r, buf))) return buf;
  snprintf(buf, sizeof buf, "XrResult(%d)", (int)r); return buf;
}
#define XR_CHECK(expr, what) do { XrResult _r = (expr); if (XR_FAILED(_r)) { HOST_LOGE("%s failed: %s", what, xrResultName(instance_, _r)); return false; } } while (0)

bool OpenXrDevice::createInstance(android_app* app) {
  app_ = app;
#ifdef __ANDROID__
  PFN_xrInitializeLoaderKHR initLoader = nullptr;
  xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", (PFN_xrVoidFunction*)&initLoader);
  if (initLoader) {
    XrLoaderInitInfoAndroidKHR li{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    li.applicationVM = app->activity->vm; li.applicationContext = app->activity->clazz;
    initLoader((const XrLoaderInitInfoBaseHeaderKHR*)&li);
  }
#endif
  uint32_t n = 0;
  if (XR_FAILED(xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr))) { HOST_LOGE("no OpenXR runtime (xrEnumerateInstanceExtensionProperties failed)"); return false; }
  std::vector<XrExtensionProperties> props(n, {XR_TYPE_EXTENSION_PROPERTIES});
  xrEnumerateInstanceExtensionProperties(nullptr, n, &n, props.data());
  auto has = [&](const char* name) { for (auto& p : props) if (!strcmp(p.extensionName, name)) return true; return false; };
#ifdef __ANDROID__
  std::vector<const char*> exts = { XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME, XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME };
  { std::string all; for (auto& p : props) { all += all.empty() ? "" : " "; all += p.extensionName; } HOST_LOGI("OpenXR runtime extensions: %s", all.c_str()); }
#else
  // Desktop (the Linux host on Monado / WiVRn, WP-18b): the host's EGL context through XR_MNDX_egl_enable, the only
  // EGL binding a desktop runtime offers. The graphics requirements still come from a KHR enable extension (the
  // runtime refuses a session before they are asked): the GLES one where listed, else desktop GL's.
  std::vector<const char*> exts = { XR_MNDX_EGL_ENABLE_EXTENSION_NAME };
  glReqExt_ = has(XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME) ? XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME : has("XR_KHR_opengl_enable") ? "XR_KHR_opengl_enable" : nullptr;  // by name: its macro needs XR_USE_GRAPHICS_API_OPENGL (desktop GL headers)
  if (glReqExt_) exts.push_back(glReqExt_);
  { std::string all; for (auto& p : props) { all += all.empty() ? "" : " "; all += p.extensionName; } HOST_LOGI("OpenXR runtime extensions: %s", all.c_str()); }
#endif
  for (auto* e : exts) if (!has(e)) { HOST_LOGE("required OpenXR extension missing: %s", e); return false; }
  auto opt = [&](const char* name, bool& flag) { flag = has(name); if (flag) exts.push_back(name); HOST_LOGI("ext %s: %s", name, flag ? "yes" : "no"); };
  opt(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME, extRefresh_);
  opt(XR_EXT_LOCAL_FLOOR_EXTENSION_NAME, extLocalFloor_);
#ifdef __ANDROID__
  opt(XR_KHR_ANDROID_THREAD_SETTINGS_EXTENSION_NAME, extThread_);
#endif
#ifndef _WIN32
  opt(kTimespecExt, extTimespec_);
#endif
  opt(XR_FB_FOVEATION_EXTENSION_NAME, extFoveation_);
  bool fovCfg = false; opt(XR_FB_FOVEATION_CONFIGURATION_EXTENSION_NAME, fovCfg);
  opt(XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME, extSwapUpdate_);
  opt(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME, extPerf_);
  // Asked for by the game only (host.json xr.perf.metrics / dynamicScale / gpuGate, xr.layerSettings.sharpen).
  if (perfGov_.config().metrics) opt(XR_META_PERFORMANCE_METRICS_EXTENSION_NAME, extPerfMetrics_);
  if (sharpen_ != SharpenMode::kOff) opt(XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME, extLayerSettings_);
  opt(XR_EXT_HAND_TRACKING_EXTENSION_NAME, extHand_);
  opt(XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME, extHandAim_);
  opt(XR_FB_COLOR_SPACE_EXTENSION_NAME, extColorSpace_);
  if (renderModels_.enabled()) {  // host.json xr.renderModels: the runtime's own controller models
    bool uuid = false; opt(XR_EXT_UUID_EXTENSION_NAME, uuid);
    opt(XR_EXT_RENDER_MODEL_EXTENSION_NAME, extRenderModel_);
    opt(XR_EXT_INTERACTION_RENDER_MODEL_EXTENSION_NAME, extInteractionModel_);
  }
  if (!fovCfg || !extSwapUpdate_) extFoveation_ = false;  // xrUpdateSwapchainFB (the only way to hand a swapchain a profile) lives in XR_FB_swapchain_update_state
  // immersive-ar: passthrough under the eye buffer, the room's anchors as planes and meshes, the system's room setup.
  opt(XR_FB_PASSTHROUGH_EXTENSION_NAME, sceneExt_.passthrough);
  opt(XR_FB_SPATIAL_ENTITY_EXTENSION_NAME, sceneExt_.spatialEntity);
  opt(XR_FB_SPATIAL_ENTITY_QUERY_EXTENSION_NAME, sceneExt_.query);
  opt(XR_FB_SPATIAL_ENTITY_CONTAINER_EXTENSION_NAME, sceneExt_.container);
  opt(XR_FB_SPATIAL_ENTITY_STORAGE_EXTENSION_NAME, sceneExt_.storage);  // the LOCAL-storage query filter belongs to this extension
  opt(XR_FB_SCENE_EXTENSION_NAME, sceneExt_.scene);
  opt(XR_FB_SCENE_CAPTURE_EXTENSION_NAME, sceneExt_.sceneCapture);
  opt(XR_META_SPATIAL_ENTITY_MESH_EXTENSION_NAME, sceneExt_.meshMeta);
  // Anchors ride on the spatial entity extensions above. The room's shared space (host.json xr.sharedSpaces): one
  // anchor shared to a group, and the discovery of nearby headsets running this app.
  anchorExt_.spatialEntity = sceneExt_.spatialEntity; anchorExt_.query = sceneExt_.query; anchorExt_.storage = sceneExt_.storage;
  if (sharedSpaces_) {
    opt(XR_META_SPATIAL_ENTITY_SHARING_EXTENSION_NAME, anchorExt_.sharing);
    opt(XR_META_SPATIAL_ENTITY_GROUP_SHARING_EXTENSION_NAME, anchorExt_.groupSharing);
    opt(XR_META_COLOCATION_DISCOVERY_EXTENSION_NAME, anchorExt_.colocation);
  }

  XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
#ifdef __ANDROID__
  XrInstanceCreateInfoAndroidKHR android{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
  android.applicationVM = app->activity->vm; android.applicationActivity = app->activity->clazz;
  ci.next = &android;
#endif
  strncpy(ci.applicationInfo.applicationName, "webxr-host", XR_MAX_APPLICATION_NAME_SIZE - 1);
  ci.applicationInfo.applicationVersion = 1;
  strncpy(ci.applicationInfo.engineName, "webxr-host", XR_MAX_ENGINE_NAME_SIZE - 1);
  ci.applicationInfo.engineVersion = 1;
  ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
  ci.enabledExtensionCount = (uint32_t)exts.size(); ci.enabledExtensionNames = exts.data();
  XrResult r = xrCreateInstance(&ci, &instance_);
  if (XR_FAILED(r)) { HOST_LOGE("xrCreateInstance failed: %d", (int)r); return false; }
  XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES}; xrGetInstanceProperties(instance_, &ip);
  HOST_LOGI("OpenXR runtime: %s %u.%u.%u", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion), XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));

  XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO}; sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  XR_CHECK(xrGetSystem(instance_, &sgi, &system_), "xrGetSystem");
  { uint32_t nb = 0; xrEnumerateEnvironmentBlendModes(instance_, system_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &nb, nullptr);
    std::vector<XrEnvironmentBlendMode> modes(nb);
    if (nb) xrEnumerateEnvironmentBlendModes(instance_, system_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, nb, &nb, modes.data());
    std::string list;
    for (auto m : modes) {
      list += list.empty() ? "" : " ";
      list += m == XR_ENVIRONMENT_BLEND_MODE_OPAQUE ? "opaque" : m == XR_ENVIRONMENT_BLEND_MODE_ADDITIVE ? "additive" : m == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND ? "alpha-blend" : "other";
      if (m == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) envAlphaBlend_ = true;
    }
    HOST_LOGI("environment blend modes: %s", list.empty() ? "none" : list.c_str()); }
  XrSystemHandTrackingPropertiesEXT handProps{XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT};
  XrSystemPassthroughProperties2FB ptProps{XR_TYPE_SYSTEM_PASSTHROUGH_PROPERTIES2_FB};
  XrSystemPassthroughPropertiesFB ptProps1{XR_TYPE_SYSTEM_PASSTHROUGH_PROPERTIES_FB};  // the pre-v3 shape, which some runtimes fill instead
  XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
  ptProps.next = &ptProps1;
  handProps.next = sceneExt_.passthrough ? (void*)&ptProps : nullptr;
  sp.next = extHand_ ? (void*)&handProps : (sceneExt_.passthrough ? (void*)&ptProps : nullptr);
  XR_CHECK(xrGetSystemProperties(instance_, system_, &sp), "xrGetSystemProperties");
  systemName_ = sp.systemName;
  if (extHand_ && !handProps.supportsHandTracking) extHand_ = false;
  scene_.setSystemPassthrough(sceneExt_.passthrough && ((ptProps.capabilities & XR_PASSTHROUGH_CAPABILITY_BIT_FB) || ptProps1.supportsPassthrough));
  if (sceneExt_.passthrough) HOST_LOGI("passthrough system props: capabilities 0x%llx, supportsPassthrough %d", (unsigned long long)ptProps.capabilities, (int)ptProps1.supportsPassthrough);
  HOST_LOGI("passthrough: %s, scene: %s, scene capture: %s, mesh: %s", (sceneExt_.passthrough && ((ptProps.capabilities & XR_PASSTHROUGH_CAPABILITY_BIT_FB) || ptProps1.supportsPassthrough)) ? "yes" : "no", (sceneExt_.spatialEntity && sceneExt_.query && sceneExt_.scene) ? "yes" : "no", sceneExt_.sceneCapture ? "yes" : "no", sceneExt_.meshMeta ? "yes" : "no");
  HOST_LOGI("system: %s, max swapchain %ux%u, hands %d", sp.systemName, sp.graphicsProperties.maxSwapchainImageWidth, sp.graphicsProperties.maxSwapchainImageHeight, extHand_);

  uint32_t vc = 0;
  XR_CHECK(xrEnumerateViewConfigurationViews(instance_, system_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &vc, nullptr), "xrEnumerateViewConfigurationViews");
  if (vc != 2) { HOST_LOGE("expected 2 views, got %u", vc); return false; }
  viewConfigs_[0] = viewConfigs_[1] = {XR_TYPE_VIEW_CONFIGURATION_VIEW};
  XR_CHECK(xrEnumerateViewConfigurationViews(instance_, system_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &vc, viewConfigs_), "xrEnumerateViewConfigurationViews");
  recW_ = viewConfigs_[0].recommendedImageRectWidth; recH_ = viewConfigs_[0].recommendedImageRectHeight;
  HOST_LOGI("recommended eye buffer %dx%d (max %ux%u), samples %u", recW_, recH_, viewConfigs_[0].maxImageRectWidth, viewConfigs_[0].maxImageRectHeight, viewConfigs_[0].recommendedSwapchainSampleCount);

  if (extThread_) xrGetInstanceProcAddr(instance_, "xrSetAndroidApplicationThreadKHR", &pfnSetThread_);
  if (extTimespec_ && XR_FAILED(xrGetInstanceProcAddr(instance_, "xrConvertTimeToTimespecTimeKHR", &pfnTimeToTimespec_))) pfnTimeToTimespec_ = nullptr;
  if (extRefresh_) {
    xrGetInstanceProcAddr(instance_, "xrEnumerateDisplayRefreshRatesFB", (PFN_xrVoidFunction*)&pfnEnumRates_);
    xrGetInstanceProcAddr(instance_, "xrGetDisplayRefreshRateFB", (PFN_xrVoidFunction*)&pfnGetRate_);
    xrGetInstanceProcAddr(instance_, "xrRequestDisplayRefreshRateFB", (PFN_xrVoidFunction*)&pfnReqRate_);
  }
  if (extFoveation_) {
    xrGetInstanceProcAddr(instance_, "xrCreateFoveationProfileFB", (PFN_xrVoidFunction*)&pfnCreateFov_);
    xrGetInstanceProcAddr(instance_, "xrDestroyFoveationProfileFB", (PFN_xrVoidFunction*)&pfnDestroyFov_);
    xrGetInstanceProcAddr(instance_, "xrUpdateSwapchainFB", (PFN_xrVoidFunction*)&pfnUpdateSwapchain_);
    if (!foveationSupported()) { HOST_LOGW("foveation extensions listed but entry points missing; foveation off"); extFoveation_ = false; }
  }
  if (extPerf_) xrGetInstanceProcAddr(instance_, "xrPerfSettingsSetPerformanceLevelEXT", (PFN_xrVoidFunction*)&pfnPerfLevel_);
  if (extPerfMetrics_) {
    xrGetInstanceProcAddr(instance_, "xrEnumeratePerformanceMetricsCounterPathsMETA", (PFN_xrVoidFunction*)&pfnEnumPerfPaths_);
    xrGetInstanceProcAddr(instance_, "xrSetPerformanceMetricsStateMETA", (PFN_xrVoidFunction*)&pfnSetPerfState_);
    xrGetInstanceProcAddr(instance_, "xrQueryPerformanceMetricsCounterMETA", (PFN_xrVoidFunction*)&pfnQueryPerfCounter_);
    if (!pfnEnumPerfPaths_ || !pfnSetPerfState_ || !pfnQueryPerfCounter_) {
      HOST_LOGW("perf metrics: XR_META_performance_metrics listed but entry points missing; disabled");
      extPerfMetrics_ = false;
    } else {
      enumeratePerfMetricPaths();
    }
  }
  return true;
}

bool OpenXrDevice::createSession(Egl& egl) {
#ifdef __ANDROID__
  PFN_xrGetOpenGLESGraphicsRequirementsKHR getReq = nullptr;
  xrGetInstanceProcAddr(instance_, "xrGetOpenGLESGraphicsRequirementsKHR", (PFN_xrVoidFunction*)&getReq);
  XrGraphicsRequirementsOpenGLESKHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
  if (getReq) { getReq(instance_, system_, &req); HOST_LOGI("GLES required %u.%u .. %u.%u", XR_VERSION_MAJOR(req.minApiVersionSupported), XR_VERSION_MINOR(req.minApiVersionSupported), XR_VERSION_MAJOR(req.maxApiVersionSupported), XR_VERSION_MINOR(req.maxApiVersionSupported)); }

  XrGraphicsBindingOpenGLESAndroidKHR gb{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
  gb.display = egl.display(); gb.config = egl.config(); gb.context = egl.context();
#else
  // The requirements call the runtime insists on (the structures of the GL and GLES variants share one layout).
  if (glReqExt_) {
    const bool es = !strcmp(glReqExt_, XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME);
    PFN_xrVoidFunction getReq = nullptr;
    xrGetInstanceProcAddr(instance_, es ? "xrGetOpenGLESGraphicsRequirementsKHR" : "xrGetOpenGLGraphicsRequirementsKHR", &getReq);
    XrGraphicsRequirementsOpenGLESKHR req{es ? XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR : XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_KHR};
    if (getReq) { ((PFN_xrGetOpenGLESGraphicsRequirementsKHR)getReq)(instance_, system_, &req);
      HOST_LOGI("%s required %u.%u .. %u.%u", es ? "GLES" : "GL", XR_VERSION_MAJOR(req.minApiVersionSupported), XR_VERSION_MINOR(req.minApiVersionSupported), XR_VERSION_MAJOR(req.maxApiVersionSupported), XR_VERSION_MINOR(req.maxApiVersionSupported)); }
  }
  XrGraphicsBindingEGLMNDX gb{XR_TYPE_GRAPHICS_BINDING_EGL_MNDX};
  gb.getProcAddress = reinterpret_cast<PFN_xrEglGetProcAddressMNDX>(eglGetProcAddress); gb.display = egl.display(); gb.config = egl.config(); gb.context = egl.context();
#endif
  XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO}; sci.next = &gb; sci.systemId = system_;
  XR_CHECK(xrCreateSession(instance_, &sci, &session_), "xrCreateSession");

  uint32_t nsp = 0; xrEnumerateReferenceSpaces(session_, 0, &nsp, nullptr);
  std::vector<XrReferenceSpaceType> spaces(nsp); xrEnumerateReferenceSpaces(session_, nsp, &nsp, spaces.data());
  auto hasSpace = [&](XrReferenceSpaceType t) { return std::find(spaces.begin(), spaces.end(), t) != spaces.end(); };
  XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO}; rs.poseInReferenceSpace.orientation.w = 1;
  rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL; XR_CHECK(xrCreateReferenceSpace(session_, &rs, &localSpace_), "local space");
  rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW; XR_CHECK(xrCreateReferenceSpace(session_, &rs, &viewSpace_), "view space");
  if (hasSpace(XR_REFERENCE_SPACE_TYPE_STAGE)) { rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE; XR_CHECK(xrCreateReferenceSpace(session_, &rs, &stageSpace_), "stage space"); updateBounds(); }
  if (preferLocalFloor_ && extLocalFloor_ && hasSpace(XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR_EXT)) {
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR_EXT; XR_CHECK(xrCreateReferenceSpace(session_, &rs, &floorSpace_), "local-floor space");
  }
  HOST_LOGI("reference spaces: local, view%s%s%s", stageSpace_ ? ", stage" : "", floorSpace_ ? ", local-floor (the base)" : "",
    preferLocalFloor_ && !floorSpace_ ? " (local-floor asked for but unavailable)" : "");

  if (extColorSpace_) {
    PFN_xrSetColorSpaceFB setCs = nullptr; xrGetInstanceProcAddr(instance_, "xrSetColorSpaceFB", (PFN_xrVoidFunction*)&setCs);
    if (setCs) { XrResult r = setCs(session_, XR_COLOR_SPACE_REC709_FB); HOST_LOGI("color space REC709: %s", xrResultName(instance_, r)); }
  }
  enumerateRefreshRates();
  scene_.init(instance_, session_, sceneExt_);
  anchors_.init(instance_, session_, anchorExt_);
  if (!input_.create(instance_, session_, extHand_, extHandAim_)) HOST_LOGW("input setup failed; continuing without controllers");
  renderModels_.create(instance_, session_, extRenderModel_, extInteractionModel_);
  return true;
}

void OpenXrDevice::updateBounds() {
  XrExtent2Df ext{};
  if (stageSpace_ && XR_SUCCEEDED(xrGetReferenceSpaceBoundsRect(session_, XR_REFERENCE_SPACE_TYPE_STAGE, &ext))) { boundsW_ = ext.width; boundsD_ = ext.height; HOST_LOGI("stage bounds %.2f x %.2f m", boundsW_, boundsD_); }
  else boundsW_ = boundsD_ = 0;
}

void OpenXrDevice::enumerateRefreshRates() {
  rates_.clear(); rate_ = 0;
  if (!extRefresh_ || !pfnEnumRates_) return;
  uint32_t n = 0; pfnEnumRates_(session_, 0, &n, nullptr); rates_.resize(n); pfnEnumRates_(session_, n, &n, rates_.data());
  pfnGetRate_(session_, &rate_);
  std::string s; for (float r : rates_) { char b[16]; snprintf(b, sizeof b, "%.0f ", r); s += b; }
  HOST_LOGI("refresh rates: [%s] current %.0f", s.c_str(), rate_);
}

bool OpenXrDevice::requestRefreshRate(float hz) {
  if (!extRefresh_ || !pfnReqRate_) return false;
  XrResult r = pfnReqRate_(session_, hz);
  HOST_LOGI("request refresh %.0f Hz: %s", hz, xrResultName(instance_, r));
  return XR_SUCCEEDED(r);
}

// WebXR fixedFoveation 0..1 onto XR_FB_foveation's four levels: nearest of 0, 1/3, 2/3, 1 (the example levels
// the WebXR spec and MDN give for "none, low, medium, maximum", which is what the Quest Browser maps to).
static XrFoveationLevelFB foveationLevelFor(float v) {
  int i = (int)(v * 3.0f + 0.5f); if (i < 0) i = 0; if (i > 3) i = 3;
  return (XrFoveationLevelFB)i;  // NONE 0, LOW 1, MEDIUM 2, HIGH 3
}
static const char* foveationName(int l) { static const char* n[] = {"NONE", "LOW", "MEDIUM", "HIGH"}; return l >= 0 && l < 4 ? n[l] : "unset"; }

bool OpenXrDevice::setFoveation(float level01) {
  if (!(level01 >= 0)) level01 = 0; if (level01 > 1) level01 = 1;
  fovWanted_ = level01;
  if (swapchain_ == XR_NULL_HANDLE) return foveationSupported();  // applied by createSwapchain before the first frame
  return applyFoveation();
}

// Hands the current swapchain a profile for fovWanted_. The profile is destroyed right after xrUpdateSwapchainFB:
// the spec lets it go once applied ("does not affect the foveation parameters of the swapchain"), so nothing leaks
// per call. On Quest's GLES runtime this ends up as QCOM_texture_foveated parameters on every swapchain image;
// no XrSwapchainCreateInfoFoveationFB flag is needed (its two flags are for Vulkan FDM and GLES scaled-bin opt-in).
bool OpenXrDevice::applyFoveation() {
  if (fovWanted_ < 0 || swapchain_ == XR_NULL_HANDLE) return false;
  if (!foveationSupported()) { HOST_LOGW("foveation swapchain #%u: %.2f wanted, XR_FB_foveation unavailable", swapchainSerial_, fovWanted_); return false; }
  XrFoveationLevelFB lvl = foveationLevelFor(fovWanted_);
  if ((int)lvl == fovApplied_ && fovDynamic_ == fovAppliedDynamic_) return true;
  XrFoveationLevelProfileCreateInfoFB lp{XR_TYPE_FOVEATION_LEVEL_PROFILE_CREATE_INFO_FB};
  lp.level = lvl; lp.verticalOffset = 0;  // degrees; Quest's own default, and WebXR has no way to ask for another
  lp.dynamic = fovDynamic_ ? XR_FOVEATION_DYNAMIC_LEVEL_ENABLED_FB : XR_FOVEATION_DYNAMIC_DISABLED_FB;
  XrFoveationProfileCreateInfoFB pc{XR_TYPE_FOVEATION_PROFILE_CREATE_INFO_FB}; pc.next = &lp;
  XrFoveationProfileFB profile = XR_NULL_HANDLE;
  XrResult r = pfnCreateFov_(session_, &pc, &profile);
  if (XR_SUCCEEDED(r)) {
    XrSwapchainStateFoveationFB st{XR_TYPE_SWAPCHAIN_STATE_FOVEATION_FB}; st.profile = profile;
    r = pfnUpdateSwapchain_(swapchain_, (XrSwapchainStateBaseHeaderFB*)&st);
    pfnDestroyFov_(profile);
  }
  HOST_LOGI("foveation swapchain #%u: %.2f -> %s%s offset 0: %s", swapchainSerial_, fovWanted_, foveationName(lvl), fovDynamic_ ? " dynamic" : "", xrResultName(instance_, r));
  if (XR_FAILED(r)) return false;
  fovApplied_ = (int)lvl; fovAppliedDynamic_ = fovDynamic_;
  return true;
}

static const char* perfLevelName(int l) {
  switch (l) { case XR_PERF_SETTINGS_LEVEL_POWER_SAVINGS_EXT: return "PS"; case XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT: return "SL";
    case XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT: return "SH"; case XR_PERF_SETTINGS_LEVEL_BOOST_EXT: return "BOOST"; default: return "-"; }
}

// Sets CPU and GPU to start (or BOOST while boosted), each capped by the last thermal notification for its domain.
void OpenXrDevice::applyPerfLevels() {
  if (!perfGov_.config().enabled || !pfnPerfLevel_ || session_ == XR_NULL_HANDLE) return;
  for (int d = 0; d < 2; ++d) {
    int want = perfGov_.desiredLevel(d, perfCap_[d]);
    if (want == perfLevel_[d]) continue;
    XrPerfSettingsDomainEXT dom = d == 0 ? XR_PERF_SETTINGS_DOMAIN_CPU_EXT : XR_PERF_SETTINGS_DOMAIN_GPU_EXT;
    XrResult r = pfnPerfLevel_(session_, dom, (XrPerfSettingsLevelEXT)want);
    HOST_LOGI("perf %s %s -> %s: %s", d == 0 ? "cpu" : "gpu", perfLevelName(perfLevel_[d]), perfLevelName(want), xrResultName(instance_, r));
    if (XR_SUCCEEDED(r)) perfLevel_[d] = want;
  }
}

void OpenXrDevice::enumeratePerfMetricPaths() {
  perfPathAppGpu_ = XR_NULL_PATH;
  perfPathAppCpu_ = XR_NULL_PATH;
  perfPathGpuUtil_ = XR_NULL_PATH;
  if (!extPerfMetrics_ || !pfnEnumPerfPaths_ || instance_ == XR_NULL_HANDLE) return;
  uint32_t count = 0;
  XrResult r = pfnEnumPerfPaths_(instance_, 0, &count, nullptr);
  if (XR_FAILED(r) || count == 0) {
    HOST_LOGW("perf metrics: xrEnumeratePerformanceMetricsCounterPathsMETA failed or empty (%s, count=%u)", xrResultName(instance_, r), count);
    return;
  }
  std::vector<XrPath> paths(count);
  r = pfnEnumPerfPaths_(instance_, count, &count, paths.data());
  if (XR_FAILED(r)) {
    HOST_LOGW("perf metrics: counter path read failed (%s)", xrResultName(instance_, r));
    return;
  }
  std::string listed;
  for (uint32_t i = 0; i < count; ++i) {
    char buf[XR_MAX_PATH_LENGTH] = {};
    uint32_t len = 0;
    if (XR_FAILED(xrPathToString(instance_, paths[i], sizeof buf, &len, buf))) continue;
    if (!listed.empty()) listed += ' ';
    listed += buf;
    if (!strcmp(buf, "/perfmetrics_meta/app/gpu_frametime")) perfPathAppGpu_ = paths[i];
    else if (!strcmp(buf, "/perfmetrics_meta/app/cpu_frametime")) perfPathAppCpu_ = paths[i];
    else if (!strcmp(buf, "/perfmetrics_meta/device/gpu_utilization")) perfPathGpuUtil_ = paths[i];
  }
  HOST_LOGI("perf metrics: %u paths (%s) matched gpu=%d cpu=%d util=%d", count, listed.c_str(),
            perfPathAppGpu_ != XR_NULL_PATH, perfPathAppCpu_ != XR_NULL_PATH, perfPathGpuUtil_ != XR_NULL_PATH);
}

void OpenXrDevice::setPerfMetricsEnabled(bool enabled) {
  if (!extPerfMetrics_ || !pfnSetPerfState_ || session_ == XR_NULL_HANDLE) {
    perfMetricsActive_ = false;
    return;
  }
  if (enabled && perfPathAppGpu_ == XR_NULL_PATH && perfPathAppCpu_ == XR_NULL_PATH && perfPathGpuUtil_ == XR_NULL_PATH) {
    perfMetricsActive_ = false;
    return;
  }
  XrPerformanceMetricsStateMETA st{XR_TYPE_PERFORMANCE_METRICS_STATE_META};
  st.enabled = enabled ? XR_TRUE : XR_FALSE;
  XrResult r = pfnSetPerfState_(session_, &st);
  perfMetricsActive_ = enabled && XR_SUCCEEDED(r);
  HOST_LOGI("perf metrics: %s: %s", enabled ? "enable" : "disable", xrResultName(instance_, r));
}

bool OpenXrDevice::queryPerfMetricCounter(XrPath path, float maxValid, float& outVal) const {
  if (!perfMetricsActive_ || !pfnQueryPerfCounter_ || session_ == XR_NULL_HANDLE || path == XR_NULL_PATH) return false;
  XrPerformanceMetricsCounterMETA c{XR_TYPE_PERFORMANCE_METRICS_COUNTER_META};
  if (XR_FAILED(pfnQueryPerfCounter_(session_, path, &c))) return false;
  if (!(c.counterFlags & XR_PERFORMANCE_METRICS_COUNTER_ANY_VALUE_VALID_BIT_META)) return false;
  float v = -1.0f;
  if (c.counterFlags & XR_PERFORMANCE_METRICS_COUNTER_FLOAT_VALUE_VALID_BIT_META) v = c.floatValue;
  else if (c.counterFlags & XR_PERFORMANCE_METRICS_COUNTER_UINT_VALUE_VALID_BIT_META) v = (float)c.uintValue;
  else return false;
  if (!std::isfinite(v) || v < 0.0f || v > maxValid) return false;
  outVal = v;
  return true;
}

// Per frame, no allocation: queries XR_META_performance_metrics (when active) and delegates windowing,
// hysteresis, oscillation backoff, and GPU-gated dynamic scaling to PerfGovernor.
void OpenXrDevice::perfFrame(XrTime predicted, XrDuration period) {
  const bool active = state_ == XR_SESSION_STATE_FOCUSED || state_ == XR_SESSION_STATE_VISIBLE;
  float appGpuMs = -1.0f, appCpuMs = -1.0f, gpuUtil = -1.0f;
  if (active && perfMetricsActive_) {
    if (queryPerfMetricCounter(perfPathAppGpu_, kMaxPerfMetricFrameMs, appGpuMs)) {
      perfMetricsGpuMs_ = appGpuMs;
      perfStatGpuSum_ += appGpuMs;
      perfStatGpuCount_++;
    }
    if (queryPerfMetricCounter(perfPathAppCpu_, kMaxPerfMetricFrameMs, appCpuMs)) {
      perfMetricsCpuMs_ = appCpuMs;
      perfStatCpuSum_ += appCpuMs;
      perfStatCpuCount_++;
    }
    if (queryPerfMetricCounter(perfPathGpuUtil_, kMaxPerfMetricUtilPct, gpuUtil)) {
      perfMetricsGpuUtil_ = gpuUtil;
      perfStatUtilSum_ += gpuUtil;
      perfStatUtilCount_++;
    }
  }
  const auto res = perfGov_.onFrame((int64_t)predicted, (int64_t)period, active, pfnPerfLevel_ != nullptr, appGpuMs, appCpuMs);
  if (res.action == PerfGovernor::Action::kBoost) {
    if (res.hasHwGpu) HOST_LOGI("perf: %d/%d frames missed (hw gpu %.2fms cpu %.2fms), boosting (dwell %d windows%s)", res.misses, res.frames, res.avgAppGpuMs, res.avgAppCpuMs, res.nextRequiredStable, res.oscillated ? ", backoff" : "");
    else if (res.oscillated) HOST_LOGI("perf: %d/%d frames missed, boosting (dwell %d windows, backoff)", res.misses, res.frames, res.nextRequiredStable);
    else HOST_LOGI("perf: %d/%d frames missed, boosting", res.misses, res.frames);
    applyPerfLevels();
  } else if (res.action == PerfGovernor::Action::kStepDown) {
    if (res.heldOut) HOST_LOGI("perf: BOOST held %d windows since the last bad one (xr.perf.maxBoostWindows), back to %s", res.heldWindows, perfLevelName(perfGov_.config().startLevel));
    else HOST_LOGI("perf: %d stable windows, back to %s", res.stableCount, perfLevelName(perfGov_.config().startLevel));
    applyPerfLevels();
  }
  if (res.scaleChanged) {
    const int eyeW = scArray_ > 1 ? scW_ : scW_ / 2;
    const int rw = alignScaledExtent(eyeW, res.scale, perfGov_.config().dynamicScale.align);
    const int rh = alignScaledExtent(scH_, res.scale, perfGov_.config().dynamicScale.align);
    if (res.hasHwGpu) HOST_LOGI("perf: dynamic scale -> %.2f (%dx%d, hw gpu %.2fms cpu %.2fms%s)", res.scale, rw, rh, res.avgAppGpuMs, res.avgAppCpuMs, res.scaleOscillated ? ", backoff" : "");
    else HOST_LOGI("perf: dynamic scale -> %.2f (%dx%d%s)", res.scale, rw, rh, res.scaleOscillated ? ", backoff" : "");
  }
}

// The rect offered to the page for the frame being located: the governor's scale (or the forced one) of each eye,
// its extent a multiple of the tile alignment, in the image's lower left corner. Same thread as perfFrame.
void OpenXrDevice::fillWantRect(XrFrameInfo& out) const {
  out.wantRect[0] = out.wantRect[1] = out.wantRect[2] = out.wantRect[3] = 0;
  const float sc = perfGov_.currentScale();
  if (sc >= 0.999f || scW_ <= 0 || scH_ <= 0) return;
  const int eyeW = scArray_ > 1 ? scW_ : scW_ / 2;
  const int align = perfGov_.config().dynamicScale.align;
  const int w = alignScaledExtent(eyeW, sc, align), h = alignScaledExtent(scH_, sc, align);
  if (w >= eyeW && h >= scH_) return;
  out.wantRect[2] = w; out.wantRect[3] = h;
  if (perfGov_.config().dynamicScale.centered) { out.wantRect[0] = (eyeW - w) / 2 / align * align; out.wantRect[1] = (scH_ - h) / 2 / align * align; }
}

std::string OpenXrDevice::perfLine() {
  char b[192];
  int n = snprintf(b, sizeof b, "fov %s perf cpu %s gpu %s miss %d", foveationName(fovApplied_), perfLevelName(perfLevel_[0]), perfLevelName(perfLevel_[1]), perfGov_.takeMissesStat());
  const auto& ds = perfGov_.config().dynamicScale;
  if (ds.enabled || ds.forceScale < 0.999f) {  // the scale offered; the page's own is in the frame it submits
    const int eyeW = scArray_ > 1 ? scW_ : scW_ / 2;
    const float sc = perfGov_.currentScale();
    n += snprintf(b + n, sizeof b - n, " scale %.2f %dx%d", sc, alignScaledExtent(eyeW, sc, ds.align), alignScaledExtent(scH_, sc, ds.align));
  }
  if (perfStatGpuCount_ > 0 || perfStatCpuCount_ > 0) {
    const double avgGpu = perfStatGpuCount_ > 0 ? perfStatGpuSum_ / perfStatGpuCount_ : -1.0;
    const double avgCpu = perfStatCpuCount_ > 0 ? perfStatCpuSum_ / perfStatCpuCount_ : -1.0;
    const double avgUtil = perfStatUtilCount_ > 0 ? perfStatUtilSum_ / perfStatUtilCount_ : -1.0;
    if (avgUtil >= 0.0) snprintf(b + n, sizeof b - n, " hw gpu %.2fms cpu %.2fms util %.0f%%", avgGpu, avgCpu, avgUtil);
    else snprintf(b + n, sizeof b - n, " hw gpu %.2fms cpu %.2fms", avgGpu, avgCpu);
    perfStatGpuSum_ = perfStatCpuSum_ = perfStatUtilSum_ = 0.0;
    perfStatGpuCount_ = perfStatCpuCount_ = perfStatUtilCount_ = 0;
  }
  return b;
}

bool OpenXrDevice::createSwapchain(const SwapchainDesc& d) {
  destroySwapchain();
  BindingGuard keep("swapchain");  // the runtime leaves its images' binding behind (gl/binding_guard.h)
  bindGuardFrames_ = kBindGuardFrames;  // and again on each image's first acquire / release / submit
  if (rates_.empty()) enumerateRefreshRates();  // a session created with the headset off lists none; ask again now
  // Re-read the recommended view size now: queried while the headset is off (a launch from the
  // desk) the runtime answers 1920x1080, and the eye buffer must follow what it says at session time.
  { uint32_t vc = 2; XrViewConfigurationView v[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    if (XR_SUCCEEDED(xrEnumerateViewConfigurationViews(instance_, system_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &vc, v)) && vc >= 1 && v[0].recommendedImageRectWidth > 0) {
      if ((int)v[0].recommendedImageRectWidth != recW_ || (int)v[0].recommendedImageRectHeight != recH_) HOST_LOGI("recommended eye buffer now %ux%u (was %dx%d)", v[0].recommendedImageRectWidth, v[0].recommendedImageRectHeight, recW_, recH_);
      recW_ = v[0].recommendedImageRectWidth; recH_ = v[0].recommendedImageRectHeight; viewConfigs_[0] = v[0]; viewConfigs_[1] = v[1]; } }
  uint32_t nf = 0; xrEnumerateSwapchainFormats(session_, 0, &nf, nullptr);
  std::vector<int64_t> fmts(nf); xrEnumerateSwapchainFormats(session_, nf, &nf, fmts.data());
  int64_t fmt = d.glFormat;
  if (std::find(fmts.begin(), fmts.end(), fmt) == fmts.end()) { HOST_LOGW("swapchain format 0x%llx unsupported; using 0x%llx", (long long)fmt, (long long)fmts[0]); fmt = fmts[0]; }
  XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
  ci.format = fmt; ci.sampleCount = std::max(1, d.samples);
  ci.width = d.width > 0 ? d.width : (uint32_t)(recW_ * (d.scale > 0 ? d.scale : 1.0)); ci.height = d.height > 0 ? d.height : (uint32_t)(recH_ * (d.scale > 0 ? d.scale : 1.0));
  ci.faceCount = 1; ci.arraySize = std::max(1, d.arraySize); ci.mipCount = 1;
  if (ci.arraySize == 1) ci.width *= 2;  // side-by-side
  XR_CHECK(xrCreateSwapchain(session_, &ci, &swapchain_), "xrCreateSwapchain");
  swapchainSerial_++; fovApplied_ = -1;
  uint32_t ni = 0; xrEnumerateSwapchainImages(swapchain_, 0, &ni, nullptr);
  std::vector<XrSwapchainImageOpenGLESKHR> imgs(ni, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
  XR_CHECK(xrEnumerateSwapchainImages(swapchain_, ni, &ni, (XrSwapchainImageBaseHeader*)imgs.data()), "xrEnumerateSwapchainImages");
  scImages_.clear(); for (auto& i : imgs) scImages_.push_back(i.image);
  scW_ = ci.width; scH_ = ci.height; scArray_ = ci.arraySize; scFormat_ = fmt;
  if (d.srgbView && fmt == 0x8C43 /*GL_SRGB8_ALPHA8*/) {
    using TextureView = void (GL_APIENTRY*)(GLuint, GLenum, GLuint, GLenum, GLuint, GLuint, GLuint, GLuint);
    const char* ext = (const char*)glGetString(GL_EXTENSIONS);
    TextureView view = nullptr;
    if (ext && strstr(ext, "GL_OES_texture_view")) view = (TextureView)eglGetProcAddress("glTextureViewOES");
    else if (ext && strstr(ext, "GL_EXT_texture_view")) view = (TextureView)eglGetProcAddress("glTextureViewEXT");
    const GLenum target = ci.arraySize > 1 ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D;
    bool ok = view != nullptr;
    while (glGetError() != GL_NO_ERROR) {}
    for (size_t i = 0; ok && i < scImages_.size(); ++i) {
      GLuint v = 0; glGenTextures(1, &v);
      view(v, target, scImages_[i], GL_RGBA8, 0, 1, 0, ci.arraySize);
      if (glGetError() != GL_NO_ERROR) { glDeleteTextures(1, &v); ok = false; break; }
      scViews_.push_back(v);
    }
    if (ok) { scImages_ = scViews_; scFormat_ = 0x8058; HOST_LOGI("swapchain #%u: sRGB images drawn through RGBA8 views", swapchainSerial_); }
    else {
      if (!scViews_.empty()) glDeleteTextures((GLsizei)scViews_.size(), scViews_.data());
      scViews_.clear();
      HOST_LOGW("swapchain #%u: no RGBA8 views of its sRGB images (%s); colours are encoded twice", swapchainSerial_, view ? "glTextureView failed" : "no texture views");
    }
  }
  HOST_LOGI("swapchain #%u %ux%u x%u fmt 0x%llx, %u images", swapchainSerial_, ci.width, ci.height, ci.arraySize, (long long)fmt, ni);
  // A new swapchain starts unfoveated: hand it the remembered level now, before its first frame.
  if (fovWanted_ >= 0) applyFoveation();
  else HOST_LOGI("foveation swapchain #%u: NONE (not set)%s", swapchainSerial_, foveationSupported() ? "" : ", XR_FB_foveation unavailable");
  unpremultiplied_ = d.unpremultiplied;
  blendAlpha_ = d.passthrough && (scene_.startPassthrough() || envAlphaBlend_);
  if (d.passthrough && !blendAlpha_) HOST_LOGW("passthrough asked for but unavailable; compositing opaque");
  if (d.scene) scene_.startScene();
  return true;
}

void OpenXrDevice::destroySwapchain() {
  if (!scViews_.empty()) { glDeleteTextures((GLsizei)scViews_.size(), scViews_.data()); scViews_.clear(); }
  if (swapchain_) { xrDestroySwapchain(swapchain_); swapchain_ = XR_NULL_HANDLE; scImages_.clear(); }
  fovApplied_ = -1;
  if (blendAlpha_) scene_.stopPassthrough(); blendAlpha_ = false;
  if (scene_.sceneActive()) scene_.stopScene();
}

#ifdef __ANDROID__
bool OpenXrDevice::declareThread(XrAndroidThreadTypeKHR type, uint32_t tid) {
  if (!pfnSetThread_ || !session_) return false;
  XrResult r = ((PFN_xrSetAndroidApplicationThreadKHR)pfnSetThread_)(session_, type, tid);
  if (XR_FAILED(r)) { HOST_LOGW("xrSetAndroidApplicationThreadKHR(%d, %u): %s", (int)type, tid, xrResultName(instance_, r)); return false; }
  return true;
}
#endif

bool OpenXrDevice::beginSession() {
  XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO}; bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
  XR_CHECK(xrBeginSession(session_, &bi), "xrBeginSession");
  running_ = true; input_.attach(); renderModels_.markDirty(); HOST_LOGI("session begun");
  perfGov_.resetSession();
  const PerfConfig& pc = perfGov_.config();
  if (!extPerf_) HOST_LOGI("perf: XR_EXT_performance_settings unavailable");
  else if (!pc.enabled) HOST_LOGI("perf: levels left to the runtime (host.json xr.perf.enabled false)");
  else { HOST_LOGI("perf: start %s, adaptive %d (window %d frames, miss ratio %.2f, %d stable windows)", perfLevelName(pc.startLevel), pc.adaptive, pc.window, pc.missRatio, pc.stableWindows); perfLevel_[0] = perfLevel_[1] = -1; applyPerfLevels(); }
  // From here on: only what a game asked for (xr.perf.*, xr.layerSettings); a game that asked for nothing logs none of it.
  const bool governs = extPerf_ && pfnPerfLevel_ && pc.enabled && pc.adaptive;
  if (governs && (pc.stableMissRatio >= 0.0f || pc.backoffStep > 0 || pc.gpuGate || !pc.boostGpu))
    HOST_LOGI("perf: stable ratio %.3f, dwell %d..%d windows (backoff %d), boost held at most %d windows, boostGpu %d, gpuGate %d", pc.stableMissRatio, pc.stableWindows, pc.maxStableWindows, pc.backoffStep, pc.maxBoostWindows, pc.boostGpu, pc.gpuGate);
  perfMetricsGpuMs_ = perfMetricsCpuMs_ = perfMetricsGpuUtil_ = -1.0f;
  perfStatGpuSum_ = perfStatCpuSum_ = perfStatUtilSum_ = 0.0;
  perfStatGpuCount_ = perfStatCpuCount_ = perfStatUtilCount_ = 0;
  if (pc.metrics) { if (extPerfMetrics_) setPerfMetricsEnabled(true); else HOST_LOGI("perf metrics: XR_META_performance_metrics unavailable"); }
  // The scale moves on measured GPU time only, at the governor's BOOST: without either it stays at 1.
  const bool scaleOk = governs && perfMetricsActive_ && perfPathAppGpu_ != XR_NULL_PATH;
  perfGov_.setScaleAllowed(scaleOk);
  if (pc.dynamicScale.enabled && !scaleOk)
    HOST_LOGW("perf: dynamicScale stays at 1.0: it needs %s", !extPerf_ || !pfnPerfLevel_ ? "XR_EXT_performance_settings" : !pc.enabled || !pc.adaptive ? "xr.perf.enabled and xr.perf.adaptive" : "the app GPU frame time of XR_META_performance_metrics");
  if (pc.dynamicScale.enabled || pc.dynamicScale.forceScale < 0.999f) HOST_LOGI("perf: dynamicScale enabled=%d forceScale=%.2f gpuBudget=%.2f gpuRecover=%.2f steps=%zu down=%d up=%d..%d align=%d", pc.dynamicScale.enabled && scaleOk, pc.dynamicScale.forceScale, pc.dynamicScale.gpuBudgetRatio, pc.dynamicScale.gpuRecoverRatio, pc.dynamicScale.steps.size(), pc.dynamicScale.downWindows, pc.dynamicScale.upWindows, pc.dynamicScale.maxUpWindows, pc.dynamicScale.align);
  layerSettingsActive_ = false;
  if (sharpen_ != SharpenMode::kOff) HOST_LOGI("layerSettings: sharpen %s, XR_FB_composition_layer_settings %s", host::sharpenModeName(sharpen_), extLayerSettings_ ? "present" : "absent: no sharpening");
  return true;
}
bool OpenXrDevice::endSession() { if (perfMetricsActive_) setPerfMetricsEnabled(false); if (beforeSessionEnd) beforeSessionEnd(); XR_CHECK(xrEndSession(session_), "xrEndSession"); running_ = false; HOST_LOGI("session ended"); return true; }
void OpenXrDevice::requestExit() { if (session_ && running_) xrRequestExitSession(session_); exitRequested_ = true; }

bool OpenXrDevice::pollEvents() {
  XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
  while (xrPollEvent(instance_, &ev) == XR_SUCCESS) {
    switch (ev.type) {
      case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
        auto* e = (XrEventDataSessionStateChanged*)&ev; state_ = e->state;
        static const char* names[] = {"UNKNOWN", "IDLE", "READY", "SYNCHRONIZED", "VISIBLE", "FOCUSED", "STOPPING", "LOSS_PENDING", "EXITING"};
        HOST_LOGI("session state %s", (int)state_ < 9 ? names[(int)state_] : "?");
        if (state_ == XR_SESSION_STATE_READY) beginSession();
        else if (state_ == XR_SESSION_STATE_STOPPING) endSession();
        else if (state_ == XR_SESSION_STATE_EXITING || state_ == XR_SESSION_STATE_LOSS_PENDING) return false;
        break; }
      case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING: HOST_LOGE("instance loss pending"); return false;
      case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING: {
        // A recentre moves LOCAL (and usually STAGE with it): the page's local and local-floor follow LOCAL, so only
        // a LOCAL change is a `reset` for the page, sent once that change applies. A STAGE change alone (the runtime
        // announces one when the session starts, and on a boundary change) only updates the bounds.
        auto* e = (XrEventDataReferenceSpaceChangePending*)&ev;
        const bool local = e->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL, same = local && lastResetAt_ && e->changeTime <= lastResetAt_;
        if (local && !same) {
          const XrTime deadline = e->changeTime + 300000000;  // 300 ms in ns (referenceSpaceReset)
          if (!refPending_ || deadline > refDeadline_) refDeadline_ = deadline;
          refPending_ = true;
        }
        HOST_LOGI("reference space %d changes at %lld (pose valid %d)%s", (int)e->referenceSpaceType, (long long)e->changeTime, (int)e->poseValid, !local ? "" : same ? ", the recentre already reset" : ", reset pending");
        updateBounds(); break; }
      case XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB: { auto* e = (XrEventDataDisplayRefreshRateChangedFB*)&ev; rate_ = e->toDisplayRefreshRate; rateChanged_ = true; HOST_LOGI("refresh rate %.0f -> %.0f", e->fromDisplayRefreshRate, e->toDisplayRefreshRate); break; }
      case XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED: HOST_LOGI("interaction profile changed"); renderModels_.markDirty(); break;
      case XR_TYPE_EVENT_DATA_INTERACTION_RENDER_MODELS_CHANGED_EXT: renderModels_.markDirty(); break;
      case XR_TYPE_EVENT_DATA_PERF_SETTINGS_EXT: {
        auto* e = (XrEventDataPerfSettingsEXT*)&ev;
        static const char* sub[] = {"?", "compositing", "rendering", "thermal"};
        auto notif = [](int l) { return l == XR_PERF_SETTINGS_NOTIF_LEVEL_NORMAL_EXT ? "normal" : l == XR_PERF_SETTINGS_NOTIF_LEVEL_WARNING_EXT ? "warning" : l == XR_PERF_SETTINGS_NOTIF_LEVEL_IMPAIRED_EXT ? "impaired" : "?"; };
        int d = e->domain == XR_PERF_SETTINGS_DOMAIN_GPU_EXT ? 1 : 0;
        HOST_LOGW("perf event: %s %s %s -> %s", d ? "gpu" : "cpu", (int)e->subDomain >= 1 && (int)e->subDomain <= 3 ? sub[e->subDomain] : "?", notif(e->fromLevel), notif(e->toLevel));
        if (e->subDomain == XR_PERF_SETTINGS_SUB_DOMAIN_THERMAL_EXT) {
          // Thermal: no BOOST once warned; SUSTAINED_LOW once impaired (the runtime is throttling anyway); lifted on normal.
          perfCap_[d] = e->toLevel == XR_PERF_SETTINGS_NOTIF_LEVEL_IMPAIRED_EXT ? XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT : e->toLevel == XR_PERF_SETTINGS_NOTIF_LEVEL_WARNING_EXT ? XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT : XR_PERF_SETTINGS_LEVEL_BOOST_EXT;
          applyPerfLevels();
        }
        break; }
      default: if (!anchors_.handleEvent(ev)) scene_.handleEvent(ev); break;
    }
    ev = {XR_TYPE_EVENT_DATA_BUFFER};
  }
  return true;
}

bool OpenXrDevice::waitFrame() {
  if (!running_) return false;
  XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO}; frameState_ = {XR_TYPE_FRAME_STATE};
  auto nowMs = [] { return (double)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() / 1000.0; };
  double tA = nowMs();
  if (XR_FAILED(xrWaitFrame(session_, &wi, &frameState_))) return false;
  // A runtime without XR_FB_display_refresh_rate (a desktop runtime may lack it) still has a display period: the
  // rate is that, announced to the page like a refresh change when it first becomes known or moves.
  if (!extRefresh_ && frameState_.predictedDisplayPeriod > 0) {
    const float hz = (float)(1e9 / (double)frameState_.predictedDisplayPeriod);
    if (std::fabs(hz - rate_) > 0.5f) { rate_ = hz; rates_ = {hz}; rateChanged_ = true; HOST_LOGI("display period %.2f ms: %.1f Hz", frameState_.predictedDisplayPeriod / 1e6, hz); }
  }
  double tB = nowMs();
  // A frame not to be drawn, handed back at once: Horizon OS does that for a session left READY under a system
  // dialog (a permission's, given up on), and the loop ran 360 times a second for nothing (Quest 3, v210). Such a
  // frame waits out the display period since the last, as xrWaitFrame does when it paces. Not where it paces: one
  // that took half a period or more is left alone.
  if (!frameState_.shouldRender && wakeMs_ > 0) {
    double period = frameState_.predictedDisplayPeriod > 0 ? frameState_.predictedDisplayPeriod / 1e6 : 1000.0 / (rate_ > 0 ? rate_ : 72.0);
    period = std::min(std::max(period, 5.0), 50.0);
    if (tB - wakeMs_ < period / 2) { std::this_thread::sleep_for(std::chrono::microseconds((int64_t)((wakeMs_ + period - tB) * 1000))); tB = nowMs(); }
  }
  prof_[0] += tB - tA; wakeMs_ = tB;
  return true;
}

bool OpenXrDevice::beginFrame(XrFrameInfo& out, double loopNowMs) { return waitFrame() && beginWaited(out, loopNowMs); }

bool OpenXrDevice::beginWaited(XrFrameInfo& out, double loopNowMs) {
  if (!running_) return false;
  if (!beginOnly()) return false;
  locateWaited(out, loopNowMs);
  acquire(out);
  return true;
}

void OpenXrDevice::setClockOrigin(double loopNowMs) {
  clockOriginMs_ = (double)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() / 1e6 - loopNowMs;
  clockOrigin_ = true;
  HOST_LOGI("display time: %s", pfnTimeToTimespec_ ? "XrTime on the loop clock (XR_KHR_convert_timespec_time)" : "now + one period (no XR_KHR_convert_timespec_time)");
}

static double xrNowMs() { return (double)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() / 1000.0; }

bool OpenXrDevice::beginOnly() {
  BindingGuard keep("xr begin", &bindGuardHits_, bindGuardFrames_ > 0);
  if (!running_) return false;
  const double tB = xrNowMs();
  XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
  if (XR_FAILED(xrBeginFrame(session_, &bi))) return false;
  prof_[1] += xrNowMs() - tB;
  return true;
}

void OpenXrDevice::locateWaited(XrFrameInfo& out, double loopNowMs) {
  const double tC = xrNowMs();
  perfFrame(frameState_.predictedDisplayTime, frameState_.predictedDisplayPeriod);
  out.displayTime = frameState_.predictedDisplayTime; out.shouldRender = frameState_.shouldRender;
  // The predicted display time on the loop's clock (performance.now), what a browser hands rAF: XrTime converted to
  // CLOCK_MONOTONIC where the runtime can, else now + one period. Never equal to or before the last one handed out.
  double ms = loopNowMs + frameState_.predictedDisplayPeriod / 1e6;
  if (pfnTimeToTimespec_ && clockOrigin_) {
    struct timespec ts {};
    if (XR_SUCCEEDED(((PfnTimeToTimespec)pfnTimeToTimespec_)(instance_, frameState_.predictedDisplayTime, &ts))) ms = (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6 - clockOriginMs_;
  }
  if (lastDisplayMs_ >= 0 && !(ms > lastDisplayMs_)) ms = lastDisplayMs_ + 0.001;
  out.displayTimeMs = lastDisplayMs_ = ms;
  XrSpace base = baseSpace();
  XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO}; li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO; li.displayTime = out.displayTime; li.space = base;
  XrViewState vs{XR_TYPE_VIEW_STATE}; XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}; uint32_t nv = 0;
  xrLocateViews(session_, &li, &vs, 2, &nv, views);
  out.viewCount = nv;
  for (uint32_t i = 0; i < nv; ++i) {
    auto& v = out.views[i]; const auto& p = views[i].pose;
    v.pos[0] = p.position.x; v.pos[1] = p.position.y; v.pos[2] = p.position.z;
    v.quat[0] = p.orientation.x; v.quat[1] = p.orientation.y; v.quat[2] = p.orientation.z; v.quat[3] = p.orientation.w;
    v.fovL = views[i].fov.angleLeft; v.fovR = views[i].fov.angleRight; v.fovU = views[i].fov.angleUp; v.fovD = views[i].fov.angleDown;
    out.viewPose[i] = p; out.viewFov[i] = views[i].fov;
  }
  if (base != localSpace_) {
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION}; xrLocateSpace(localSpace_, base, out.displayTime, &loc);
    out.localInBasePos[0] = loc.pose.position.x; out.localInBasePos[1] = loc.pose.position.y; out.localInBasePos[2] = loc.pose.position.z;
    out.localInBaseQuat[0] = loc.pose.orientation.x; out.localInBaseQuat[1] = loc.pose.orientation.y; out.localInBaseQuat[2] = loc.pose.orientation.z; out.localInBaseQuat[3] = loc.pose.orientation.w;
  }
  if (scene_.sceneActive()) scene_.locate(base, out.displayTime);
  out.sceneGeneration = scene_.generation();
  anchors_.locate(base, out.displayTime, loopNowMs);
  const double tD = xrNowMs(); prof_[2] += tD - tC;
  input_.sync(session_, base, out.displayTime, out.input);
  renderModels_.update(input_.gripSpaces(), out.displayTime);
  prof_[3] += xrNowMs() - tD;
  out.width = scW_; out.height = scH_; out.arraySize = scArray_; fillWantRect(out);
  out.appGpuTimeMs = perfMetricsGpuMs_; out.appCpuTimeMs = perfMetricsCpuMs_; out.gpuUtilPct = perfMetricsGpuUtil_;
}

void OpenXrDevice::acquire(XrFrameInfo& out) {
  BindingGuard keep("xr acquire", &bindGuardHits_, bindGuardFrames_ > 0);
  const double tE = xrNowMs();
  out.colorTexture = 0; out.width = scW_; out.height = scH_; out.arraySize = scArray_;
  if (out.shouldRender && swapchain_) {
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_SUCCEEDED(xrAcquireSwapchainImage(swapchain_, &ai, &out.imageIndex))) {
      XrSwapchainImageWaitInfo wi2{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO}; wi2.timeout = XR_INFINITE_DURATION;
      if (XR_SUCCEEDED(xrWaitSwapchainImage(swapchain_, &wi2))) out.colorTexture = scImages_[out.imageIndex];
      else { xrReleaseSwapchainImage(swapchain_, nullptr); }
      prof_[4] += xrNowMs() - tE; profN_++;
    }
  }
}

std::string OpenXrDevice::profileLine() {
  char b[160]; int n = profN_ > 0 ? profN_ : 1;
  snprintf(b, sizeof b, "waitFrame %.2f begin %.2f views %.2f input %.2f acquire %.2f", prof_[0] / n, prof_[1] / n, prof_[2] / n, prof_[3] / n, prof_[4] / n);
  for (double& v : prof_) v = 0; profN_ = 0; return b;
}

void OpenXrDevice::endFrame(const XrFrameInfo& f, bool submit) {
  if (!running_) return;
  { BindingGuard keep("xr submit", &bindGuardHits_, bindGuardFrames_ > 0); endFrameGuarded(f, submit); }
  bindGuardFrameDone();
}  // the guard restores here; then the window: renewed while the runtime still changes bindings, counted down otherwise
void OpenXrDevice::bindGuardFrameDone() {
  if (bindGuardHits_) bindGuardFrames_ = kBindGuardFrames; else if (bindGuardFrames_ > 0) bindGuardFrames_--;
  bindGuardHits_ = 0;
}
void OpenXrDevice::endFrameGuarded(const XrFrameInfo& f, bool submit) {
  if (f.colorTexture) { XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO}; xrReleaseSwapchainImage(swapchain_, &ri); }
  XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
  XrCompositionLayerSettingsFB layerSettings{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
  const XrCompositionLayerBaseHeader* layers[2] = {(XrCompositionLayerBaseHeader*)&layer, nullptr};
  // Quest composites passthrough as a LAYER (the runtime offers only OPAQUE as a blend mode): it goes under the
  // projection layer, whose texels are then blended by their alpha — what the browser does for immersive-ar.
  XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO}; ei.displayTime = f.displayTime; ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
  if (submit && f.colorTexture && f.shouldRender) {
    // The rect the page drew this frame's views into (f.toldRect, the dynamic scale), or the whole eye: nothing
    // here asks the governor, which has moved on to a later frame when frames are pipelined.
    const int fullW = scArray_ > 1 ? scW_ : scW_ / 2;
    int rx = 0, ry = 0, rw = fullW, rh = scH_;
    if (f.toldRect[2] > 0 && f.toldRect[3] > 0 && f.toldRect[0] >= 0 && f.toldRect[1] >= 0 && f.toldRect[0] + f.toldRect[2] <= fullW && f.toldRect[1] + f.toldRect[3] <= scH_) { rx = f.toldRect[0]; ry = f.toldRect[1]; rw = f.toldRect[2]; rh = f.toldRect[3]; }
    for (uint32_t i = 0; i < 2; ++i) {
      projViews_[i] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}; projViews_[i].pose = f.viewPose[i]; projViews_[i].fov = f.viewFov[i];
      projViews_[i].subImage.swapchain = swapchain_;
      projViews_[i].subImage.imageArrayIndex = scArray_ > 1 ? i : 0;
      int eyeW = scArray_ > 1 ? scW_ : scW_ / 2;
      projViews_[i].subImage.imageRect.offset = {(scArray_ > 1 ? 0 : (int)i * eyeW) + rx, ry};
      projViews_[i].subImage.imageRect.extent = {rw, rh};
    }
    layer.space = baseSpace(); layer.viewCount = 2; layer.views = projViews_; layer.layerFlags = 0;
    const float curScale = (float)rw / (float)fullW;
    const bool sharpenOn = host::shouldApplySharpening(sharpen_, extLayerSettings_, curScale);
    if (sharpenOn) {
      layerSettings.next = nullptr;
      layerSettings.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB;
      layer.next = &layerSettings;
    }
    if (sharpenOn != layerSettingsActive_.load(std::memory_order_relaxed)) {
      layerSettingsActive_.store(sharpenOn, std::memory_order_relaxed);
      HOST_LOGI("layerSettings: projection QUALITY_SHARPENING %s (mode=%s scale=%.2f)", sharpenOn ? "ON" : "OFF", host::sharpenModeName(sharpen_), curScale);
    }
    ei.layerCount = 1; ei.layers = layers;
    const XrCompositionLayerBaseHeader* pt = blendAlpha_ ? scene_.passthroughLayer() : nullptr;
    if (pt) {
      layers[0] = pt; layers[1] = (XrCompositionLayerBaseHeader*)&layer; ei.layerCount = 2;
      layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | (unpremultiplied_ ? XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT : 0);
    } else if (blendAlpha_ && envAlphaBlend_) {
      // No passthrough layer (SteamVR on the Steam Frame): the compositor blends the eye buffer with the world by
      // its alpha.
      ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND;
      layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | (unpremultiplied_ ? XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT : 0);
    }
  }
  XrResult r = xrEndFrame(session_, &ei);
  if (XR_FAILED(r)) HOST_LOGW("xrEndFrame: %s", xrResultName(instance_, r));
}

void OpenXrDevice::destroy() {
  renderModels_.destroy();
  input_.destroy();
  scene_.destroy();
  anchors_.destroy();
  destroySwapchain();
  if (localSpace_) xrDestroySpace(localSpace_); if (stageSpace_) xrDestroySpace(stageSpace_); if (viewSpace_) xrDestroySpace(viewSpace_);
  if (floorSpace_) xrDestroySpace(floorSpace_);
  localSpace_ = stageSpace_ = viewSpace_ = floorSpace_ = XR_NULL_HANDLE;
  if (session_) xrDestroySession(session_); session_ = XR_NULL_HANDLE;
  if (instance_) xrDestroyInstance(instance_); instance_ = XR_NULL_HANDLE;
}

}  // namespace host
