#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Wire.h>
#include "plantae_math.h"   // pure arithmetic, shared with tests/
#include "plantae_selftest.h" // assertions over it, served at /selftest
#include <Adafruit_ADS1X15.h>
#include <Preferences.h>
#include <ArduinoOTA.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include "FS.h"
#include "LittleFS.h"
#include <math.h>
#include <esp_system.h>
#include <time.h>
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/FreeRTOS.h"

String isoUtcFromEpoch(time_t epoch);

// -------------------------------------------------------------
// Wi-Fi / Cloud Configuration
// -------------------------------------------------------------
char staSsid[33]     = "";
char staPassword[65] = "";

// Local setup access point. Keep this available while STA connects to the internet.
const char* AP_SSID = "Plantae-Hub";
const char* AP_PASSWORD = "plantaetest";

// Supabase project URL is taken from the original sketch.
// IMPORTANT: the key that was pasted into the original sketch was a placeholder,
// not a usable Supabase API key. Put your real project's publishable/anon key here.
const char* SUPABASE_HOST = "mcwajvtxxkhksbdxnplk.supabase.co";
const char* SUPABASE_REST_URL = "https://mcwajvtxxkhksbdxnplk.supabase.co/rest/v1/telemetry_logs";
// Enter the Supabase publishable/anon key from the dashboard and store it in NVS.
char supabaseApiKey[256] = "";
// The project's publishable key: the same one the public website ships in its
// page source. It identifies the project and grants nothing by itself; every
// device call is still checked against that device's own SEC- token. Used when
// no key has been saved on the device, so a freshly flashed or erased board
// uploads without anyone having to paste a key into it.
const char* SUPABASE_DEFAULT_KEY = "sb_publishable_l54wcylv2cIkrZHO1fjPmQ_Y069DSyz";

// Cloud Pairing Variables
// UUID is deterministic from the hardware MAC. Token is random and stored in NVS.
char cloudUUID[64]   = "";
char cloudToken[64]  = "";
bool cloudSync       = true;
unsigned long lastCloudPush = 0;

unsigned long lastCloudPull = 0;
unsigned long lastCloudCommandPoll = 0;
unsigned long lastWiFiAttempt = 0;
unsigned long lastTimeSyncAttempt = 0;
bool networkTimeValid = false;
volatile bool cloudHttpBusy = false;
unsigned long lastTelemetrySuccessAt = 0;
SemaphoreHandle_t cloudMutex = nullptr;
SemaphoreHandle_t networkMutex = nullptr;
SemaphoreHandle_t measurementMutex = nullptr;
SemaphoreHandle_t i2cMutex = nullptr;
// The single global `prefs` object is reached from BOTH cores: the web
// handlers and calibration capture run in loop() on core 1, while
// executeCloudCommand() runs inside the cloud worker on core 0. Preferences
// holds one nvs_handle_t internally, so two concurrent begin()/end() pairs
// corrupt each other's handle. Every prefs.begin() in this sketch must be
// wrapped in nvsLock()/nvsUnlock().
SemaphoreHandle_t nvsMutex = nullptr;
// Hardware-access lock: held for the whole excitation + ADC transaction so the
// measurement task and the calibration handler can never drive LEDC pins or
// reprogram the ADS1115 gain at the same time.
//
// This is deliberately SEPARATE from measurementMutex, which now guards only
// the published results. Previously one mutex did both jobs, so every reader
// (/live, /data, telemetry push) had to wait out a full ~450 ms acquisition
// and usually timed out instead -- /live was measured failing 9 requests in 10
// on real hardware. Splitting the locks means readers contend only for the
// microseconds it takes to copy the results out.
SemaphoreHandle_t hwMutex = nullptr;
TaskHandle_t measurementTaskHandle = nullptr;
volatile bool precisionCalibrationInProgress = false;
TaskHandle_t cloudWorkerHandle = nullptr;
esp_reset_reason_t bootResetReason = ESP_RST_UNKNOWN;
String bootResetReasonText = "unknown";
volatile bool rebootAfterAck = false;
// Set by the request_calibration_upload command; drained by the cloud worker.
volatile bool calibrationUploadRequested = false;
unsigned long lastCalibrationUploadAt = 0;
unsigned long lastHeartbeatAt = 0;
#define PLANTAE_FIRMWARE_VERSION "5.0.1-obsfix"
#define HEARTBEAT_INTERVAL_MS 30000UL
// How often the live push sends a snapshot. 2 s is right for a bench session
// where you want the portal to react; it is wrong for a multi-week run.
//
// Measured 11 Sep 2026: at 2 s this produces ~1,187 rows/hour, so a 14-day
// Phase 0 would add ~399,000 rows and take telemetry_logs from 137 MB past
// the 500 MB Supabase free-tier ceiling. The pilot would die around day 10
// and the only symptom would be uploads beginning to fail.
//
// A drift study does not need 3-second resolution -- the analysis works on
// per-minute means. 60 s gives ~20,000 rows over 14 days, about 5 MB.
#define CLOUD_PUSH_MIN_S   5UL
#define CLOUD_PUSH_MAX_S   3600UL
unsigned long cloudPushIntervalMs = 10000UL;   // runtime, NVS-persisted
const unsigned long CLOUD_PULL_INTERVAL_MS = 30000UL;
const unsigned long CLOUD_COMMAND_INTERVAL_MS = 5000UL;
const unsigned long WIFI_RETRY_INTERVAL_MS = 10000UL;
int lastCloudHttpCode = 0;
int lastTelemetryHttpCode = 0;
int lastCommandHttpCode = 0;
unsigned long lastCloudRxAt = 0;
String lastCloudPayload = "[]";
String lastCloudError = "";
String lastTelemetryError = "";
String lastCommandError = "";
String lastCloudTransport = "unknown";
String lastCloudResolvedIp = "";
String lastCloudCommand = "";
String lastCloudCommandResult = "";
String lastExecutedCommandId = "";
unsigned long lastCloudCommandAt = 0;
uint32_t cloudTelemetryAttempts = 0;    // HTTP posts actually attempted
uint32_t cloudTelemetrySuccesses = 0;

// -------------------------------------------------------------
// Why telemetry is not flowing
// -------------------------------------------------------------
// Measured failure, 11 Sep 2026: uploads stopped dead for 95 minutes and
// NOTHING said so. pushTelemetryToSupabase() returns early when no node
// produced a valid reading -- correct, a rejected reading must not be sent
// -- but the early return left lastCloudHttpCode holding the 200 from the
// last success. The portal, /wifi_status and the Supabase logs all showed a
// healthy device while it recorded nothing.
//
// An instrument that is not measuring has to SAY it is not measuring.
// "No error" and "no data" are different states and must not share one
// representation.
enum TelemetryState : uint8_t {
  TELE_UNKNOWN = 0,    // nothing attempted yet this boot
  TELE_OK,             // last cycle uploaded rows
  TELE_NO_VALID_READ,  // measuring, but every node was rejected
  TELE_OFFLINE,        // no Wi-Fi
  TELE_NOT_CONFIGURED, // no cloud credentials
  TELE_ERROR           // the POST itself failed
};
volatile TelemetryState telemetryState = TELE_UNKNOWN;
uint32_t telemetryNoDataCycles = 0;     // consecutive cycles with nothing to send

static const char* telemetryStateName(TelemetryState t) {
  switch (t) {
    case TELE_OK:             return "ok";
    case TELE_NO_VALID_READ:  return "no_valid_reading";
    case TELE_OFFLINE:        return "offline";
    case TELE_NOT_CONFIGURED: return "not_configured";
    case TELE_ERROR:          return "error";
    default:                  return "unknown";
  }
}
uint32_t cloudCommandAttempts = 0;
uint32_t cloudCommandSuccesses = 0;
String lastWiFiScanError = "";
unsigned long lastWiFiScanAt = 0;

WebServer server(80);

// Captive portal. Every name a phone or laptop looks up on the Plantae-Hub
// network resolves to this device, so the connectivity probe each operating
// system sends on joining lands here and is redirected to the local
// dashboard. The OS then opens that page by itself.
DNSServer captiveDns;
bool captiveDnsUp = false;
Preferences prefs;

String jsonEscape(const String& input);
void maintainWiFiConnection();
bool hwAcquire(uint32_t waitMs);
void hwRelease();
void cloudWorkerTask(void* parameter);
void hardwareMeasurementTask(void* parameter);
void initializeDeviceIdentity();
void pushTelemetryToSupabase();
bool journalAppend(uint8_t nodeIdx);
bool journalUploadBatch();
void journalLoadState();
uint32_t journalPendingRecords();
uint32_t journalSize();
bool pullTelemetryFromSupabase();
void addSupabaseAuthHeaders(HTTPClient& https);
bool pollDeviceCommandsFromSupabase();
bool acknowledgeDeviceCommand(const String& commandId, const String& result);
bool executeCloudCommand(const String& command, const String& payload, String& result);
void ensureNetworkTime();
bool probeSupabaseTransport();
bool supabaseHttpBegin(HTTPClient& https, WiFiClientSecure& client, const char* path);
String supabaseErrorBody(HTTPClient& https);
extern volatile bool driveAttachOk;
extern volatile uint8_t driveResolutionBits;
extern volatile uint32_t driveStartUs;
static uint8_t  driveAttachedIdx = 0xFF;
static uint32_t driveAttachedFreq = 0;
static uint8_t ledcResolutionFor(uint32_t freq);
void enablePlantDriveFreq(uint8_t plantIdx, uint32_t freq);
void disableAllDrives();
static bool plantGpioIsSafe(uint8_t gpio);
float measurePrecisionVpp(uint8_t plantIdx, float& noiseMv, float& qualityPct);
static float measureOffsetBaseline(uint8_t plantIdx);
float resistanceFromPrecisionVpp(uint8_t plantIdx, float vppMv);
bool  fixtureLiveSpan(uint8_t node, float& vLo, float& vHi, float& rMin, float& rMax);
void precisionFitModel(uint8_t plantIdx);
static float precisionModelPredictR(uint8_t plantIdx, float vppMv);
static bool precisionModelUsable(uint8_t plantIdx);
bool precisionCalibrationReady(uint8_t plantIdx);
void loadPrecisionCalibration();
void savePrecisionCalibrationPoint(uint8_t plantIdx, uint8_t pointIdx, float vppMv);
bool precisionPartialCalibrationValid(uint8_t plantIdx);
static void sortFloatArray(float* a, int n);
static float medianFloat(const float* a, int n);
void precisionUpdateCalibrationCount(uint8_t plantIdx);

void precisionResetRHistory(uint8_t plantIdx);
static float precisionAnchorTolerance(float anchorVppMv);
static int precisionFindBestAnchor(uint8_t plantIdx, float vppMv, float* errorPctOut);
static bool precisionBuildInverseOrder(uint8_t plantIdx, int* order, int& count);


// -------------------------------------------------------------
// Hardware Button Pins
// -------------------------------------------------------------

// -------------------------------------------------------------
// Sensor Fusion Definitions
// -------------------------------------------------------------
#define SOIL_ADC_CHAN       2   
// Below this many ADC counts nothing is plausibly connected to A2.
#define SOIL_MIN_VALID_COUNTS 1000
// Peak-to-peak counts across one sample burst above which the input is judged
// to be floating rather than driven. Provisional: it is published as
// soil_spread so it can be set against a real probe.
#define SOIL_MAX_SPREAD_COUNTS 300
int  currentSoilSpread = 0;
int  currentSoilRaw = 0;
bool soilSensorPresent = false;
int soilDryRaw   = 18500;   
int soilWetRaw   = 8200;    





// There is no demo or synthetic operating mode. Every published value comes
// from a measurement or is omitted; see the soil floating-input note below for
// the one place that rule was previously broken.

// -------------------------------------------------------------
// Multi-Frequency Sweep Config (Dynamic & Persistent)
// -------------------------------------------------------------
#define PWM_RES            8    
#define PWM_DUTY         128    

#define I2C_SDA_PIN        8
#define I2C_SCL_PIN        9

// -------------------------------------------------------------
// Dynamic Multi-Plant Channel Structure
// -------------------------------------------------------------
#define MAX_PLANTS 4

// Integration-window control. Defined here because handlers earlier in the
// file open a precise-window scope; the constants and the variable itself
// live with the coherent detector further down.
#define COH_WINDOW_FAST_MS       200
#define COH_WINDOW_PRECISE_MS   1200
extern uint32_t cohWindowMs;
// Runtime measurement settings, defined further down but referenced by
// handlers earlier in the file.
extern uint32_t cfgDriveHz;
extern uint32_t cfgFastWindowMs;
extern uint32_t cfgPreciseWindowMs;
extern uint8_t  cfgDwell;
extern bool     cfgAnchorSnap;
extern uint16_t cfgSweepMinutes;
// Bio-impedance model, layer profile and on-device learning. Defined much
// further down, but handlers earlier in the file report them.
#define ML_MIN_LEARN   40
extern float tissueR[MAX_PLANTS];
extern float tissueCnF[MAX_PLANTS];
extern float tissueCnFPhase[MAX_PLANTS];
extern float tissueFitR2[MAX_PLANTS];
extern float tissuePhaseDeg[MAX_PLANTS];
extern float dispersionLowZ[MAX_PLANTS];
extern float dispersionHighZ[MAX_PLANTS];
extern float noveltyScore[MAX_PLANTS];
extern float layerOuterOhm[MAX_PLANTS];
extern float layerMiddleOhm[MAX_PLANTS];
extern float layerInnerOhm[MAX_PLANTS];
extern float layerRatio[MAX_PLANTS];
extern float layerPenetrationPct[MAX_PLANTS];
const char* layerVerdict(uint8_t node);
extern uint32_t mlSamples[MAX_PLANTS];
// Which feature drove the novelty score, and by how much. Published because
// the aggregate alone gave no way to diagnose a runaway: see mlObserve().
const char*   mlWorstFeatureName(uint8_t n);
float         mlWorstZOf(uint8_t n);
static String mlFeaturesJson(uint8_t n);
extern uint8_t plantDx[MAX_PLANTS];
extern float plantDxConf[MAX_PLANTS];
const char* dxName(uint8_t d);
const char* dxExplain(uint8_t d);
String plainStatusJson(uint8_t i, float zNow);

extern const uint32_t SWEEP_FREQS_HZ[];
extern const uint8_t  SWEEP_FREQ_N;
// Dispersion-sweep results. Declared here because the /data and /live JSON
// builders sit well above the sweep code and now publish these rather than
// the hardcoded nulls they used to emit.
extern float    tissueR[];
extern float    tissueCnF[];
extern float    tissueCnFPhase[];
extern float    tissueFitR2[];
extern float    tissueAgreePct[];
extern uint32_t tissueAtMs[];
extern float    tissuePhaseDeg[];
extern float    dispersionLowZ[];
extern float    dispersionHighZ[];
extern bool     fixtureSolved[];
extern float cfgNtcR0;
extern float cfgNtcBeta;
extern float cfgNtcSeries;
extern bool  cfgTempSensorFitted;
extern float currentNtcOhm;
extern int16_t currentNtcRaw;
extern float airTempC;
extern float airRhPct;
extern bool  sht41Present;
extern bool     cfgWaveSine;        // sine excitation (#5)
extern uint32_t cfgCarrierHz;
extern volatile bool     sineActive;
extern volatile bool     sineLastStartOk;
extern volatile uint8_t  sineFail;
extern volatile uint8_t  sineCarrierBits;
const char* sineFailName(uint8_t c);
extern volatile uint16_t sineLutN;
extern volatile uint32_t sineUpdateHz;
extern volatile float    sineFreqErrPpm;
static uint8_t ledcResolutionFor(uint32_t freq);
void saveManualConfig();
struct PreciseWindow {
  uint32_t saved;
  PreciseWindow() : saved(cohWindowMs) { cohWindowMs = cfgPreciseWindowMs; }
  ~PreciseWindow() { cohWindowMs = saved; }
};


// ESP32-S3 OPI/Octal Flash+PSRAM boards reserve GPIO 15/16/17 for the
// internal high-speed memory bus. Keep the user's original pinout only on
// non-OPI builds. Rewire nodes 2-4 to the safe peripheral pins below when
// using an OPI module.
#if defined(CONFIG_SPIRAM_MODE_OCT) || defined(CONFIG_SPIRAM_MODE_OCTAL)
  #define PLANTAE_OCTAL_MEMORY_BUILD 1
#else
  #define PLANTAE_OCTAL_MEMORY_BUILD 0
#endif

#if PLANTAE_OCTAL_MEMORY_BUILD
  #define PLANT_NODE1_GPIO 18
  #define PLANT_NODE2_GPIO 10
  #define PLANT_NODE3_GPIO 11
  #define PLANT_NODE4_GPIO 12
#else
  #define PLANT_NODE1_GPIO 18
  #define PLANT_NODE2_GPIO 17
  #define PLANT_NODE3_GPIO 16
  #define PLANT_NODE4_GPIO 15
#endif

time_t lastMeasurementEpoch[MAX_PLANTS] = {0, 0, 0, 0};
// --- upload de-duplication ------------------------------------------
//
// Two paths upload the same measurement, and both ran unconditionally:
//
//   * the live push, every CLOUD_PUSH_INTERVAL_MS (2 s), sending the current
//     snapshot of every node;
//   * the store-and-forward journal, appending every flashLogIntervalMs
//     (10 s) and draining whenever a backlog exists.
//
// Measured against the live database: 689 rows for 581 distinct measurement
// times in one hour -- 1.19 rows per reading, ~19 % duplicated.
//
// There were two separate causes. The push interval (2 s) is SHORTER than the
// measurement cadence (~2.6 s), so the same reading was sent twice whenever no
// new one had arrived. And while the network was up the journal recorded and
// re-uploaded what the live push had already delivered.
//
// The fix for both is the same fact: a measurement has an identity, the
// per-node sequence counter. Nothing is sent twice under the same sequence,
// and the journal only records what the live path did not deliver.
uint32_t lastPushedSeq[MAX_PLANTS] = {};
bool     lastPushedSeqValid[MAX_PLANTS] = {};
// Set on a confirmed 2xx from push_device_telemetry. The journal uses it to
// decide whether the live path is actually working, rather than assuming it.
unsigned long lastPushOkMs = 0;
// How long after a confirmed push the live path is still trusted. Generous
// against the 2 s interval so an occasional failed POST does not immediately
// start double-recording, but short enough that a real outage falls through
// to the journal within seconds.
#define CLOUD_LIVE_GRACE_MS   15000UL


struct PlantChannel {
  char name[32];
  char variety[32];
  uint8_t gpio;
  float minZ;
  float maxZ;
  float vpp;
  float lastVpp;       
  float rawZ;
  float filteredZ;
  float zSweep[3];          
  float zReal[3];           
  float zImag[3];           
  float dispersionRatio;    
  float membraneCapCm_nF;   
  float phaseAngleDeg;      
  float zMinDiurnal;        
  float zMaxDiurnal;        
  float diurnalAmplitude;   
  float recoveryRatio;      
  
  float lastStableZ;
  float ewmaMean;
  float ewmaVar;
  float anomalyScore;       
  uint8_t anomalyStatus;    
  
  bool isCalculating;
  uint8_t stableCount;
  float measurementQuality;
  float measurementNoiseMv;
};

// Start with a single node. Node 2 sat on GPIO 17, which is bonded to the
// octal PSRAM die on an N16R8, so it never worked -- and nothing needs to be
// declared up front any more now that channels are detected on their own.
uint8_t numActivePlants = 1;

// ---- automatic node detection --------------------------------------------
// numActivePlants used to move only when the saved config was applied or a
// cloud command set it, so plugging a probe into a spare channel did nothing
// until somebody edited the dashboard by hand. The measurement task now probes
// one neighbouring channel on a slow cadence and adjusts the count itself.
// Smoothed millivolt readout. Declared here rather than beside its update
// function because the /data builder reads it well before that point.
// Two smoothed channels per node: 0 = millivolts, 1 = ohms.
#define VPP_DISPLAY_TAPS 5
#define DISPLAY_CHANNELS 2
#define DISP_MV 0
#define DISP_Z  1
// Measured on this board: the raw 200 ms reading scatters ~1.8 % on a fixed
// 10 k reference. An EMA averages roughly 1/alpha samples and cuts noise by
// its square root, so alpha 0.35 buys only sqrt(1/0.35) = 1.7x -- which is
// exactly the 1.80 % -> 1.07 % that was measured. alpha 0.15 averages ~6.7
// samples for sqrt(6.7) = 2.6x, and at ~2.3 readings/s it still settles in
// about 3 s, which is imperceptible against plant physiology.
#define DISPLAY_EMA_ALPHA 0.15f
float   dispRing[MAX_PLANTS][DISPLAY_CHANNELS][VPP_DISPLAY_TAPS] = {};
uint8_t dispCount[MAX_PLANTS][DISPLAY_CHANNELS] = {};
uint8_t dispHead[MAX_PLANTS][DISPLAY_CHANNELS]  = {};
float   dispValue[MAX_PLANTS][DISPLAY_CHANNELS] = {};

#define NODE_DETECT_INTERVAL_MS    15000UL
#define NODE_DETECT_CONFIRMATIONS  3
uint8_t  nodePresentStreak[MAX_PLANTS] = {};
uint8_t  nodeAbsentStreak[MAX_PLANTS]  = {};
uint32_t lastNodeDetectMs = 0;
bool     nodeDetectCheckAbsent = false;

PlantChannel plants[MAX_PLANTS] = {
  { "Snake Plant", "Sansevieria trifasciata", PLANT_NODE1_GPIO, 70000.0, 130000.0, 0.0, 0.0, -1.0, -1.0, {0,0,0}, {0,0,0}, {0,0,0}, 1.0, 0.0, 0.0, 999999.0, 0.0, 0.0, 100.0, 0.0, 0.0, 1.0, 0.0, 0, false, 0 },
  { "Tomato (Roma)", "Solanum lycopersicum",     PLANT_NODE2_GPIO,   800.0,  18000.0, 0.0, 0.0, -1.0, -1.0, {0,0,0}, {0,0,0}, {0,0,0}, 1.0, 0.0, 0.0, 999999.0, 0.0, 0.0, 100.0, 0.0, 0.0, 1.0, 0.0, 0, false, 0 },
  { "Plant Node 3", "General Crop Profile",     PLANT_NODE3_GPIO,  2000.0,  35000.0, 0.0, 0.0, -1.0, -1.0, {0,0,0}, {0,0,0}, {0,0,0}, 1.0, 0.0, 0.0, 999999.0, 0.0, 0.0, 100.0, 0.0, 0.0, 1.0, 0.0, 0, false, 0 },
  { "Plant Node 4", "General Crop Profile",     PLANT_NODE4_GPIO,  5000.0,  65000.0, 0.0, 0.0, -1.0, -1.0, {0,0,0}, {0,0,0}, {0,0,0}, 1.0, 0.0, 0.0, 999999.0, 0.0, 0.0, 100.0, 0.0, 0.0, 1.0, 0.0, 0, false, 0 }
};

Adafruit_ADS1115 ads;
bool adsConnected = false;
volatile uint8_t activePlantIndex = 0;
unsigned long lastFlashLogTime = 0;
unsigned long flashLogIntervalMs = 10000; 

// -1 means "no measurement yet", which the JSON emits as null. Starting at 0
// meant a device that had not yet read the channel published a confident
// 0 % soil moisture, indistinguishable from bone-dry soil.
int currentSoilPercent = -1;

// Exponential moving-average smoothing factor. Persisted in NVS.
float ewmaAlpha = 0.15f;

// -------------------------------------------------------------
// Precision Resistance Measurement + Per-Node Calibration
// -------------------------------------------------------------
// The measurement is ONLY trusted inside a real calibration curve captured
// from known reference resistors. No synthetic resistance/extrapolation is
// allowed. Each node owns its own curve because drive amplitude/contact paths
// can differ.
//
// 100 Hz is intentionally used for resistance mode because the ADS1115 at
// 860 SPS gives useful oversampling of a square-wave test signal.
// Primary measurement frequency, chosen by experiment rather than by habit.
//
// Repeatability was measured on a fixed resistor, 8 runs at each frequency:
//
//     30 Hz   SD 0.325 %   spread 1.07 %   residual 39.5 mV
//     70 Hz   SD 0.777 %   spread 2.67 %   residual 54.0 mV
//    100 Hz   SD 0.673 %   spread 1.63 %   residual 63.1 mV
//    140 Hz   SD 0.551 %   spread 1.53 %   residual 76.1 mV
//    200 Hz   SD 1.521 %   spread 4.08 %   residual 82.5 mV
//
// 30 Hz wins by a factor of two, and the reason is structural: the drive is a
// square wave, and at 860 SPS every odd harmonic up to the 11th (330 Hz) still
// falls below Nyquist, so the harmonic fit can remove all of them. By 140 Hz
// only the fundamental is resolvable and everything above it folds back into
// the band as unremovable error.
#define PRECISION_TEST_FREQ_HZ           30UL

// ---- coherent integration window ----------------------------------
//
// A single-bin DFT rejects a frequency completely only when the window spans
// a WHOLE number of that frequency's cycles. Any fractional remainder leaks
// through with a phase that differs on every run, which is indistinguishable
// from a real change in the reading.
//
// Three frequencies matter: the excitation, 50 Hz and 60 Hz. The mains pair
// is coherent on any multiple of 100 ms (5 cycles at 50, 6 at 60), so the
// grid is k * 100 ms, and the extra requirement is that k * freqHz be a
// multiple of 10 -- which makes the window an integer number of excitation
// cycles too.
//
// This was not being done. The stored window was 333 ms, which is 9.99
// excitation cycles at 30 Hz, 16.65 cycles of 50 Hz and 19.98 of 60 Hz --
// coherent with nothing. Worse, 333 ms was the preset labelled "Precise" and
// recommended for calibration and overnight logging, while the compiled
// default of 200 ms (6/10/12 cycles) was exactly right.
//
// At 30 Hz any multiple of 100 ms works, so 300 ms is the coherent neighbour
// of 333: 9 excitation cycles, 15 of 50 Hz, 18 of 60 Hz.

#define PRECISION_SAMPLE_COUNT             64
#define PRECISION_REPEATS                    3
#define PRECISION_CAPTURE_OBS                7
#define PRECISION_MIN_VPP_MV             0.20f
#define PRECISION_FILTER_ALPHA           0.60f
#define PRECISION_POINTS                    24

// Curve audit results. Declared here because handlers that report them
// appear earlier in the file than the audit itself.
extern bool precisionPointUsable[MAX_PLANTS][PRECISION_POINTS];
extern uint8_t precisionUsableCount[MAX_PLANTS];
extern float precisionResolvableMinOhm[MAX_PLANTS];
extern float precisionResolvableMaxOhm[MAX_PLANTS];
void precisionAuditCurve(uint8_t node);

#define PRECISION_MIN_CAL_POINTS             2
#define PRECISION_MIN_ANCHOR_GAP_MV       0.08f
#define PRECISION_ANCHOR_TOLERANCE_MV     0.03f
#define PRECISION_ANCHOR_TOLERANCE_PCT    0.75f
#define PRECISION_MAX_CAPTURE_SPREAD_PCT 12.0f
#define PRECISION_MAX_NOISE_RATIO         0.20f
#define PRECISION_FAST_CHANGE_PERCENT      3.00f
#define PRECISION_MIN_RAW_COUNTS              8
#define PRECISION_TARGET_RAW_VPP          12000
#define PRECISION_MAX_RAW_VPP              28500
#define SOIL_ADC_GAIN                       GAIN_ONE
#define SOIL_SAMPLE_COUNT                   8
#define CLOUD_TASK_STACK_BYTES              20480
#define MEASURE_TASK_STACK_BYTES            12288

// -------------------------------------------------------------
// Analog front end — physical constants
//
// These describe the AFE documented in the project wiring guide:
//
//   GPIO(100 Hz sq) --[ Rref 10k 1% ]--+--[ C 10uF ]-- PROBE A --> AD620 IN+
//                                      |                    |
//                                      |                  [ Rx ]   (tissue)
//                                      |                    |
//                                   (sense)          PROBE B --> AD620 IN-
//   AD620 REF + ADS1115 A1  <-- buffered 2.5 V mid-rail
//   330k from each AD620 input to AGND  (bias-current return)
//
// Knowing the topology is what lifts this from "curve fitting" to a real
// measurement: the divider law is no longer guessed, and the 330k bias
// resistors' loading can be removed analytically instead of being smeared
// into the calibration curve.
// -------------------------------------------------------------
#define AFE_RREF_OHMS               10000.0f   // series reference, 1% metal film
#define AFE_RBIAS_OHMS             330000.0f   // bias return, each input to AGND
#define AFE_COUPLING_UF                10.0f   // series DC block on Probe A

// Settling time after switching excitation channels.
//
// The 10 uF coupling capacitor working against ~10 kOhm gives a time constant
// of about 100 ms, so a newly selected channel needs several hundred ms before
// its DC operating point is stable. The old code waited 20 ms, which sampled
// the capacitor mid-charge and produced a reading that depended on how long
// ago the channel was switched rather than on the tissue.
#define PRECISION_CHANNEL_SETTLE_MS       650

// Readings taken per channel before moving to the next. See the note in
// hardwareMeasurementTask() -- this amortises the settling cost and is the
// single biggest lever on live refresh rate.
#define PRECISION_DWELL                     3

// Mains rejection.
//
// A 300 ms acquisition window spans exactly 15 cycles of 50 Hz AND 18 cycles
// of 60 Hz, so both mains frequencies integrate to zero -- the same trick a
// bench DMM uses when it quotes NPLC. At 860 SPS that is ~258 conversions.
#define PRECISION_MAINS_WINDOW_MS         300

// How long a reader (the /data and /live endpoints, the telemetry push, the
// flash logger) waits for a consistent snapshot of the measurement state.
//
// This used to be 20-100 ms, but hardwareMeasurementTask() holds
// measurementMutex for its ENTIRE drive + acquisition transaction: 3 repeats
// of 64 single-shot ADS1115 conversions at 860 SPS plus settling, roughly
// 250 ms. A 20 ms wait therefore lost the race almost every time -- measured
// on hardware, /live returned HTTP 503 on 9 of 10 requests, so the local
// dashboard's live view was effectively dead.
//
// 600 ms comfortably outlasts one full measurement cycle. These are readers on
// the web-server task; blocking them briefly is free, whereas failing is not.
#define MEASUREMENT_SNAPSHOT_WAIT_MS          600

// No measurement completing for this long means the acquisition task is
// wedged. Generous enough to cover calibration capture (7 observations)
// and a long channel settle without ever firing spuriously.
#define MEASURE_STALL_TIMEOUT_MS            120000UL

// -------------------------------------------------------------
// Measurement accuracy engine
//
// The existing pipeline answers "what is R?". These additions answer the two
// questions that make an R usable in the field:
//
//   1. How well do we know it?  A resistance quoted without an uncertainty
//      cannot be acted on. A reading sitting exactly on a reference anchor and
//      one extrapolated across a sparse, noisy stretch of the curve were
//      previously reported identically.
//
//   2. Is it the PLANT that changed?  Bulk electrolytic conduction moves
//      roughly 2 %/degC, and the electrode-tissue interface drifts as contact
//      gel dries. Both mimic the dehydration signal this instrument exists to
//      detect. Recording them is what separates a real diurnal water cycle
//      from the greenhouse warming up.
// -------------------------------------------------------------

// --- Saturation ------------------------------------------------
bool precisionLastSaturated[MAX_PLANTS] = {};

// Auto-zero baseline: amplifier output with the excitation disabled.
float precisionOffsetMv[MAX_PLANTS] = {};
// Which channel is currently energised, so the coupling-capacitor settling
// delay is paid only when the channel actually changes.
volatile uint8_t lastDrivenChannel = 0xFF;
// Set by a web handler that needs the hardware. The measurement task loops
// continuously and re-takes hwMutex the instant it releases it, so a
// handler competing for the same mutex can be starved indefinitely --
// which is exactly why the signal check reported "measurement engine was
// busy". FreeRTOS mutexes are priority-ordered, not FIFO-fair, so waiting
// longer does not help; the holder has to stand aside deliberately.
volatile bool hwYieldRequested = false;
// How many handlers are queued behind hwMutex. A single bool was wrong when a
// second request arrived while the first was still waiting: the first one's
// timeout cleared the flag and the second starved anyway.
volatile uint8_t hwWaiters = 0;
// Diagnostics for the "engine is busy" reply -- an operator staring at that
// message needs to know whether the acquisition task is merely slow or wedged.
volatile uint32_t hwLastAcquireWaitMs = 0;
volatile uint32_t hwHeldSinceMs = 0;
// Counts completed web-handler hardware sessions. The measurement watchdog
// treats this as liveness too: repeatedly serving /diag makes the acquisition
// task stand aside by design, and without this a busy operator bringing up an
// analog board could trip the stall reboot.
volatile uint32_t hwHandoffCount = 0;
// Readings taken on the current channel so far.
uint8_t dwellCount = 0;

// --- Uncertainty -----------------------------------------------
// 1-sigma on the reported resistance, propagated from measurement noise
// through the local slope of the calibration curve.
float precisionSigmaOhm[MAX_PLANTS] = {};
float precisionSigmaPct[MAX_PLANTS] = {};
float precisionSnrDb[MAX_PLANTS]    = {};
// How the value was obtained: "anchor" | "interp" | "reject".
const char* precisionResolveMethod[MAX_PLANTS] = { "reject", "reject", "reject", "reject" };

// --- Temperature compensation ----------------------------------
// No temperature sensor is present in the documented build, so this is a
// no-op until one is fitted or a value is supplied over the command channel.
// The compensation MATH is here and correct; what is missing is an input.
// Reported as temperature_source = "none" so the cloud can tell the
// difference between "compensated" and "assumed 25 degC".
#define TEMP_REFERENCE_C            25.0f
#define TEMP_DEFAULT_COEFF_PER_C    0.020f   // +2 %/degC, typical for sap
float  currentTemperatureC   = NAN;
extern float currentNtcCandidateC;    // see cfgTempSensorFitted
String temperatureSource     = "none";
float  tempCoeffPerC         = TEMP_DEFAULT_COEFF_PER_C;
float  precisionZComp25[MAX_PLANTS] = {};

// --- Instrument gain drift correction ---------------------------
//
// The problem, measured rather than assumed: one fixed 10 kOhm resistor read
// 9982 Ohm, then 9777, then 10100 across three sessions -- about +/-3 %.
// Within a single session the scatter is 0.55 %. The instrument is therefore
// roughly six times more REPEATABLE than it is STABLE, and the wander is the
// same size as the few-percent shift that is supposed to indicate disease.
// No amount of averaging helps, because it averages a moving baseline.
//
// The resistor did not move. Everything it is measured THROUGH is shared by
// every channel -- the excitation amplitude, the AD620 gain, the LM358 stage,
// the ADS1115 reference -- and a change in any of them scales every channel's
// Vpp by the same factor. That is the property that makes this fixable: the
// error is MULTIPLICATIVE and COMMON to all channels.
//
// So measure it. Wire one known resistor to a spare node and declare it the
// reference. However far that node's Vpp has moved from the value it had when
// the instrument was baselined IS the gain error -- whatever caused it,
// temperature, supply sag or ageing. Dividing it back out holds every other
// channel in the regime its calibration was captured in.
//
// This is NOT the temperature path above, and the distinction matters.
// tempCoeffPerC is +2 %/degC, the tempco of plant SAP: it corrects the
// specimen's physiology. This corrects the instrument. Fitting the NTC would
// not have fixed the drift above, because a metal-film resistor has no sap.
//
// Limits, stated plainly:
//   * corrects multiplicative (gain) error only. Additive offset is already
//     handled separately by measureOffsetBaseline() before every reading.
//   * it can only be as stable as the reference resistor itself. A 5 % carbon
//     film drifts ~250 ppm/degC -- 0.25 % over 10 degC, which is the floor
//     this sets. A 0.1 % metal film (25 ppm/degC) lowers that floor tenfold.
//   * it costs one channel until the mux board exists, where CH60..63 are
//     already reserved for exactly this job.
#define DRIFT_REF_NONE       0xFF
#define DRIFT_GAIN_ALPHA     0.20f   // slow on purpose: tracks drift, not noise
#define DRIFT_GAIN_MIN       0.75f
#define DRIFT_GAIN_MAX       1.35f
uint8_t  driftRefNode      = DRIFT_REF_NONE;
float    driftRefOhms      = 10000.0f;  // what the reference resistor really is
float    driftRefBaseVpp   = 0.0f;      // Vpp it produced when baselined
// The window the baseline was captured at, and why it has to be stored.
// The gain estimate is a RATIO of two Vpp measurements, so both must come
// from the same measurement regime; a baseline taken at one window and
// compared against readings at another would fold any window-dependent
// difference into the correction and hold it there permanently, looking
// exactly like drift. Rather than assume that difference is negligible, the
// baseline records its own window and correction is refused whenever the
// live window no longer matches -- the UI then asks for a re-baseline.
uint32_t driftRefBaseWindowMs = 0;
float    driftGain         = 1.0f;      // multiplies every other node's Vpp
// Manual trim. One known resistor, measured now, gives the factor that puts
// the signal back where the calibration expects it. It corrects a uniform
// gain change only, and only until the instrument drifts again.
float    trimGain          = 1.0f;
uint32_t trimSetAtMs       = 0;
float    trimRefOhms       = 0.0f;
#define TRIM_GAIN_MIN        0.95f
#define TRIM_GAIN_MAX        1.05f
void saveTrim();
// The live loop's own most recent raw signals on the first node. The trim is
// taken from these, not from a separate burst: a burst right after the drive
// is restarted read about 0.3 % lower than the running loop, which is 1.8 %
// in resistance at 47 k.
#define TRIM_RING_N 48
float    trimRing[TRIM_RING_N];
uint8_t  trimRingCount     = 0;
uint8_t  trimRingPos       = 0;
float    driftGainRaw      = 1.0f;      // latest single-shot ratio, unsmoothed
uint32_t driftUpdates      = 0;
uint32_t driftLastUpdateMs = 0;
bool     driftRefRejected  = false;     // last ratio was outside the sane band
// Readings taken just after a sweep, a calibration or a channel change are
// disturbed and must never reach the gain estimator.
//
// This is not hypothetical -- it happened. The dispersion sweep leaves the
// channel unsettled (the minute containing one measured 16.9 % scatter
// against 0.3 % either side), and those readings sat comfortably inside the
// 0.75..1.35 acceptance band. Over 44 updates the EMA walked the gain to
// +16.3 %, and that fabricated correction was then applied to every other
// node. A drift corrector that learns from disturbed data is worse than no
// corrector at all, because it is confidently wrong.
// WARMUP_SETTLE_MS and warmUpAt() live in plantae_math.h -- pure, and tested.
// Only this wrapper needs the Arduino clock, so only this wrapper stays here.
static inline bool warmUpNow() { return warmUpAt(millis()); }

#define DRIFT_SETTLE_MS      8000UL
#define DRIFT_MIN_QUALITY    90.0f
uint32_t driftSettleUntilMs = 0;
static inline void driftMarkDisturbed() { driftSettleUntilMs = millis() + DRIFT_SETTLE_MS; }

// --- post-disturbance reading discard -------------------------------
//
// A dispersion sweep drives the channel at 70/100/140/200 Hz and back, and
// leaves it unsettled. Measured: the minute containing a sweep showed 16.9 %
// scatter against ~0.3 % either side, and one +3.15 % excursion survived into
// an accuracy test. Those readings were published, logged to the flash
// journal, uploaded, and fed to the anomaly score exactly like good ones.
//
// Forcing lastDrivenChannel = 0xFF already buys one 650 ms settle, but the
// disturbance outlasts it -- the PGA range chosen during the sweep is wrong
// for 30 Hz, so the first readings back are mis-ranged as well as unsettled.
// The sweep itself solves the same problem by discarding its first
// acquisition at every frequency; this is that idea applied to the recovery.
//
// Counted rather than timed, so it cannot be defeated by a slow cycle, and
// deliberately NOT wired to routine channel changes -- those already pay
// their own settle, and discarding on every dwell rotation would throw away
// most readings on a multi-node build.
#define HW_DISCARD_AFTER_SWEEP 2
uint8_t hwDiscardReadings[MAX_PLANTS] = {};
static inline void hwMarkChannelDisturbed(uint8_t idx) {
  if (idx < MAX_PLANTS) hwDiscardReadings[idx] = HW_DISCARD_AFTER_SWEEP;
}

// --- Electrode / contact drift ---------------------------------
// A slow one-directional climb in R with no corresponding soil change is the
// signature of a drying electrode, not a drying plant. Tracked as a long
// baseline so it can be reported and subtracted from the health verdict.
#define ELECTRODE_BASELINE_ALPHA   0.002f    // ~500-sample time constant
float   electrodeBaselineZ[MAX_PLANTS]  = {};
float   electrodeDriftPct[MAX_PLANTS]   = {};
float   contactQualityPct[MAX_PLANTS]   = {};
uint32_t electrodeSampleCount[MAX_PLANTS] = {};

// --- Per-plant baseline and stress score --------------------------
//
// This is what actually makes "early signs of stress" work. Absolute
// impedance means nothing across plants -- electrode spacing and stem size
// dominate it -- so every plant is scored against ITSELF.
//
// The baseline is a very slow log-space average (time constant of days). A
// plant drying out over hours moves far faster than the baseline can follow,
// so the gap between the two IS the stress signal. Crop thresholds in the
// library are expressed against this, not against ohms.
#define BASELINE_ALPHA        0.0004f   // ~2500-sample time constant
#define BASELINE_MIN_SAMPLES     200    // before the score is trustworthy
float    baselineZ[MAX_PLANTS] = {};
uint32_t baselineCount[MAX_PLANTS] = {};
float    stressPct[MAX_PLANTS] = {};

// ---------------------------------------------------------------------
// Plain-word plant status.
//
// The slow baseline above follows the plant within minutes, so a plant that
// dries out over a day drags its own baseline up with it and never looks
// stressed. The status below is measured against something that does not
// move: the level this plant read at when the grower said "it is healthy
// and watered now". Two copies are kept, raw and temperature-corrected, and
// like is only ever compared with like.
//
// The bands are provisional. +25 % is the rise Reynolds et al. (IEEE Trans.
// AgriFood Electronics, 2023) saw within an hour of induced drought; +10 %
// is an early band set here, above this instrument's own scatter. They have
// to be confirmed by a dry-down trial on the crop in question.
// ---------------------------------------------------------------------
#define STATUS_SMOOTH_ALPHA     0.01f     // ~100 readings
#define STATUS_MIN_READINGS     100
#define STATUS_THIRSTY_PCT      10.0f
#define STATUS_DROUGHT_PCT      25.0f
#define STATUS_WET_PCT         -10.0f
#define SOIL_ANSWER_VALID_MS    (12UL * 3600UL * 1000UL)
float    statusSmoothRaw[MAX_PLANTS]  = {};
float    statusSmoothComp[MAX_PLANTS] = {};
uint32_t statusSmoothN[MAX_PLANTS]    = {};
uint32_t statusCompN[MAX_PLANTS]      = {};
float    statusRefRaw[MAX_PLANTS]     = {};
float    statusRefComp[MAX_PLANTS]    = {};
// What the grower last said about the soil, for when no soil probe is fitted.
uint8_t  soilAnswer       = 0;            // 0 none, 1 dry, 2 wet
uint32_t soilAnswerAtMs   = 0;

static inline bool soilAnswerFresh() {
  return soilAnswer != 0 && (millis() - soilAnswerAtMs) < SOIL_ANSWER_VALID_MS;
}
// Median of the last MED_N valid readings per channel. Stored next to every
// raw reading, never instead of it: one-off jumps of 15-25 % (the plant sits
// where the calibration curve is flattest) vanish from the median while the
// raw value stays available for anyone who wants it.
#define MED_N 10
float   medRing[MAX_PLANTS][MED_N] = {};
uint8_t medCount[MAX_PLANTS] = {};
uint8_t medPos[MAX_PLANTS] = {};
float medianOfLast(uint8_t idx) {
  if (idx >= MAX_PLANTS || medCount[idx] < 5) return NAN;   // too few to mean anything
  float t[MED_N];
  const uint8_t n = medCount[idx];
  for (uint8_t k = 0; k < n; ++k) t[k] = medRing[idx][k];
  for (uint8_t a = 1; a < n; ++a) {                         // insertion sort, n <= 10
    float v = t[a]; int b = a - 1;
    while (b >= 0 && t[b] > v) { t[b + 1] = t[b]; --b; }
    t[b + 1] = v;
  }
  return (n & 1) ? t[n / 2] : 0.5f * (t[n / 2 - 1] + t[n / 2]);
}


// ---------------------------------------------------------------------------
// On-device anomaly model ("Plantae AI").
// It learns, on the chip, what THIS plant normally reads at each hour of the
// local day: for every hour it keeps a running mean and variance of
//   x  = ln(median resistance)              (level)
//   dx = ln(median now / median 30 min ago)  (how fast it is moving)
// sampled once every 5 minutes. The score is how many standard deviations the
// current sample sits from what it learned for this hour:
//   score = sqrt((zx^2 + zdx^2) / 2)
// It reports nothing until each hour has at least AI_MIN_N samples (about
// three days), it never learns from a sample it already scores as unusual,
// and it slowly forgets (n capped at AI_CAP) so it follows seasonal change.
// Nothing is pre-trained: everything it knows came from this plant.
#define AI_MIN_N   30
#define AI_CAP     300.0f
#define AI_STEP_MS 300000UL
struct AiHour { float n, mx, m2x, md, m2d; };
AiHour  aiModel[MAX_PLANTS][24] = {};
float   aiHist[MAX_PLANTS][7] = {};          // medians, 5 min apart
uint8_t aiHistN[MAX_PLANTS] = {};
uint32_t aiLastMs[MAX_PLANTS] = {};
float   aiScore[MAX_PLANTS] = {NAN, NAN, NAN, NAN};
int8_t  aiHourNow[MAX_PLANTS] = {};
volatile bool aiDirty = false;

static int aiLocalHour() {
  time_t t = time(nullptr);
  if (t < 1700000000) return -1;               // clock not set yet
  return (int)(((t + 8 * 3600) / 3600) % 24);  // Philippines, UTC+8
}
static void aiAddSample(float *hv, float x, float d) {   // hv = &AiHour (float fields)
  AiHour &h = *reinterpret_cast<AiHour *>(hv);
  if (h.n >= AI_CAP) {                         // forget slowly
    const float k = (AI_CAP - 1.0f) / h.n;
    h.m2x *= k; h.m2d *= k; h.n = AI_CAP - 1.0f;
  }
  h.n += 1.0f;
  float dx = x - h.mx; h.mx += dx / h.n; h.m2x += dx * (x - h.mx);
  float dd = d - h.md; h.md += dd / h.n; h.m2d += dd * (d - h.md);
}
static int aiReadyHours(uint8_t idx) {
  int c = 0;
  for (int h = 0; h < 24; ++h) if (aiModel[idx][h].n >= AI_MIN_N) c++;
  return c;
}
static void aiObserve(uint8_t idx) {
  if (idx >= MAX_PLANTS) return;
  const uint32_t now = millis();
  if (aiHistN[idx] && now - aiLastMs[idx] < AI_STEP_MS) return;
  const float med = medianOfLast(idx);
  const int hr = aiLocalHour();
  if (!isfinite(med) || med <= 0.0f || hr < 0) return;
  aiLastMs[idx] = now;
  for (int k = 6; k > 0; --k) aiHist[idx][k] = aiHist[idx][k - 1];
  aiHist[idx][0] = med;
  if (aiHistN[idx] < 7) aiHistN[idx]++;
  aiHourNow[idx] = (int8_t)hr;
  if (aiHistN[idx] < 7) { aiScore[idx] = NAN; return; }   // need 30 min of history
  const float x = logf(med), d = logf(med / aiHist[idx][6]);
  AiHour &h = aiModel[idx][hr];
  float score = NAN;
  if (h.n >= AI_MIN_N) {
    const float sx = fmaxf(sqrtf(h.m2x / (h.n - 1.0f)), 0.01f);
    const float sd = fmaxf(sqrtf(h.m2d / (h.n - 1.0f)), 0.005f);
    const float zx = (x - h.mx) / sx, zd = (d - h.md) / sd;
    score = sqrtf(0.5f * (zx * zx + zd * zd));
  }
  aiScore[idx] = score;
  if (!(isfinite(score) && score > 4.0f)) { aiAddSample(&h.n, x, d); aiDirty = true; }
}

static void statusObserve(uint8_t idx, float z, float zComp) {
  if (idx >= MAX_PLANTS || !isfinite(z) || z <= 0.0f) return;
  medRing[idx][medPos[idx]] = z;
  medPos[idx] = (medPos[idx] + 1) % MED_N;
  if (medCount[idx] < MED_N) medCount[idx]++;
  aiObserve(idx);
  if (statusSmoothN[idx] == 0) statusSmoothRaw[idx] = z;
  else statusSmoothRaw[idx] += STATUS_SMOOTH_ALPHA * (z - statusSmoothRaw[idx]);
  if (statusSmoothN[idx] < 0xFFFFFFFFUL) statusSmoothN[idx]++;
  if (isfinite(zComp) && zComp > 0.0f) {
    if (statusCompN[idx] == 0) statusSmoothComp[idx] = zComp;
    else statusSmoothComp[idx] += STATUS_SMOOTH_ALPHA * (zComp - statusSmoothComp[idx]);
    if (statusCompN[idx] < 0xFFFFFFFFUL) statusCompN[idx]++;
  } else {
    statusCompN[idx] = 0;                 // sensor gone: start again when it returns
  }
}

// --- Diurnal recovery ---------------------------------------------
//
// A healthy plant loses turgor through the day and recovers it overnight, so
// its impedance swings on a daily cycle. When that swing COLLAPSES -- the
// plant stops recovering at night -- it is in trouble, often before the
// daytime reading looks unusual. This is the earliest indicator the device
// can produce, and it costs nothing but bookkeeping.
//
// Three things were wrong with the first version of this, and are fixed here:
//
//   1. The day boundary was the UTC day. At UTC+8 that lands at 08:00 local,
//      which cuts the morning rise in half and puts the two halves of one
//      physiological day into different windows. The boundary is now LOCAL
//      midnight, so a night and the day it opens stay together. Pre-dawn is
//      attributed to the day that follows it, which is also how pre-dawn leaf
//      water potential is conventionally reported.
//
//   2. The min and max were taken on trust. A noise spike at 03:00 became
//      "the day's maximum" and the number it produced was published as a
//      rhythm. The local hour of each extreme is now recorded and the day is
//      only accepted when the maximum falls in the afternoon and the minimum
//      at night -- which is what a diurnal rhythm IS. A day that fails the
//      phase test is discarded, not quietly reported with a smaller number.
//
//   3. One swing means nothing alone, because amplitude tracks the weather.
//      A short history of accepted days is kept so today can be compared
//      with this plant's own habit rather than with a constant.
#define DIURNAL_HISTORY_DAYS      7
#define DIURNAL_MIN_DAYS          3     // accepted days before the habit is usable
#define DIURNAL_MIN_SAMPLES      60     // readings in a day before it can be accepted
#define DIURNAL_PEAK_HOUR_LO     11     // local hours the daily maximum may fall in
#define DIURNAL_PEAK_HOUR_HI     19
#define DIURNAL_TROUGH_HOUR_LO   22     // trough window wraps past midnight
#define DIURNAL_TROUGH_HOUR_HI    8
#define DIURNAL_COLLAPSE_RATIO   0.50f  // swing / habit, below which recovery is failing
#define DIURNAL_TROUGH_RISE_PCT  12.0f  // night-time trough ratcheting up

float    diurnalMin[MAX_PLANTS] = {};
float    diurnalMax[MAX_PLANTS] = {};
uint8_t  diurnalMinHour[MAX_PLANTS] = {};
uint8_t  diurnalMaxHour[MAX_PLANTS] = {};
uint16_t diurnalSamples[MAX_PLANTS] = {};
// The local hour the current window OPENED. A device rebooted at 14:00 starts
// a window that afternoon; its high can still land in the peak window and its
// low at night, so it passes the phase test while covering only ten hours of a
// day. Accepting it would put a short swing into the habit and make every full
// day afterwards look abnormally large. A window is only a day if it began at
// the day boundary.
#define DIURNAL_MAX_START_HOUR    1
uint8_t  diurnalStartHour[MAX_PLANTS] = {};
bool     diurnalWindowPartial[MAX_PLANTS] = {};
float    diurnalAmpPct[MAX_PLANTS] = {};   // last ACCEPTED completed swing, 0 = none
uint32_t diurnalDay[MAX_PLANTS] = {};      // LOCAL day number the window belongs to
// History of accepted days: the swing, and the night trough it bottomed at.
float    diurnalAmpHist[MAX_PLANTS][DIURNAL_HISTORY_DAYS] = {};
float    diurnalTroughHist[MAX_PLANTS][DIURNAL_HISTORY_DAYS] = {};
uint8_t  diurnalHistCount[MAX_PLANTS] = {};
uint8_t  diurnalHistHead[MAX_PLANTS] = {};
float    diurnalHabitPct[MAX_PLANTS] = {};    // median accepted swing, 0 = unknown
float    diurnalRatio[MAX_PLANTS] = {};       // last swing / habit, 0 = unknown
float    troughRisePct[MAX_PLANTS] = {};      // last trough vs median trough
uint8_t  diurnalRejectedDays[MAX_PLANTS] = {};  // days thrown out by the phase test

// --- how much of the daily swing is just temperature? -----------------
//
// Sap conductivity carries tempCoeffPerC ~ 2 %/degC. A 10 degC day-night
// swing therefore moves impedance by ~20 % on its own -- which is LARGER than
// most of the stress signals this instrument is looking for, and it has the
// same 24-hour period as the turgor rhythm it would be mistaken for.
//
// So the diurnal window is tracked TWICE: once on the raw resistance and once
// on the temperature-normalised one. The difference between the two amplitudes
// is the share of the rhythm that is thermal rather than biological. Without a
// sensor the corrected figures are published as null, never as equal to the
// raw ones -- "we could not correct" and "correction changed nothing" are
// different statements.
float    diurnalMinC[MAX_PLANTS] = {};      // temperature-normalised extremes
float    diurnalMaxC[MAX_PLANTS] = {};
uint16_t diurnalTempSamples[MAX_PLANTS] = {};   // readings that had a temperature
float    diurnalAmpCorrPct[MAX_PLANTS] = {};    // last accepted swing, corrected
float    diurnalThermalSharePct[MAX_PLANTS] = {};  // NAN when unknown
bool     diurnalCorrValid[MAX_PLANTS] = {};
// The habit takes DIURNAL_MIN_DAYS of clean days to build, so a history that
// reset on every reboot would mean the recovery check never fired on a unit
// that is power-cycled -- which is every field unit. Persisted on the day it
// changes, which is at most once per plant per day.
bool     diurnalHistoryDirty = false;

// Local wall clock. The device syncs NTP in UTC on purpose -- every stored
// timestamp stays UTC -- but a diurnal window is a statement about the sun,
// so it needs the operator's offset. Manila is UTC+8.
#define TZ_OFFSET_MIN_DEFAULT   480
int32_t cfgTzOffsetMin = TZ_OFFSET_MIN_DEFAULT;

static inline uint32_t localDayNumber(time_t utc) {
  int64_t s = (int64_t)utc + (int64_t)cfgTzOffsetMin * 60;
  if (s < 0) s = 0;
  return (uint32_t)(s / 86400);
}
static inline uint8_t localHourOf(time_t utc) {
  int64_t s = (int64_t)utc + (int64_t)cfgTzOffsetMin * 60;
  int64_t d = s % 86400;
  if (d < 0) d += 86400;
  return (uint8_t)(d / 3600);
}
static inline bool diurnalHourIsPeak(uint8_t h) {
  return h >= DIURNAL_PEAK_HOUR_LO && h <= DIURNAL_PEAK_HOUR_HI;
}
static inline bool diurnalHourIsTrough(uint8_t h) {
  return h >= DIURNAL_TROUGH_HOUR_LO || h <= DIURNAL_TROUGH_HOUR_HI;
}

// Median of a short float array. Used for the diurnal habit and for the fleet
// common mode; the median rather than the mean in both places, because with
// three to seven values one bad entry moves a mean by a third of itself.
#define SMALL_MEDIAN_CAP  (DIURNAL_HISTORY_DAYS > MAX_PLANTS ? DIURNAL_HISTORY_DAYS : MAX_PLANTS)
static float smallMedian(const float* src, uint8_t n) {
  if (n == 0) return NAN;
  float buf[SMALL_MEDIAN_CAP];
  if (n > (uint8_t)SMALL_MEDIAN_CAP) n = (uint8_t)SMALL_MEDIAN_CAP;
  for (uint8_t i = 0; i < n; ++i) buf[i] = src[i];
  for (uint8_t a = 1; a < n; ++a) {          // insertion sort; n is tiny
    const float v = buf[a];
    int8_t b = (int8_t)a - 1;
    while (b >= 0 && buf[b] > v) { buf[b + 1] = buf[b]; --b; }
    buf[b + 1] = v;
  }
  return (n & 1) ? buf[n / 2] : 0.5f * (buf[n / 2 - 1] + buf[n / 2]);
}

// Fold one accepted day into the history and recompute the habit.
static void diurnalPushDay(uint8_t idx, float ampPct, float troughOhms) {
  if (idx >= MAX_PLANTS || !(ampPct > 0.0f) || !(troughOhms > 0.0f)) return;
  const uint8_t h = diurnalHistHead[idx];
  diurnalAmpHist[idx][h]    = ampPct;
  diurnalTroughHist[idx][h] = troughOhms;
  diurnalHistHead[idx] = (uint8_t)((h + 1) % DIURNAL_HISTORY_DAYS);
  if (diurnalHistCount[idx] < DIURNAL_HISTORY_DAYS) diurnalHistCount[idx]++;

  const uint8_t n = diurnalHistCount[idx];
  const float medAmp    = smallMedian(diurnalAmpHist[idx], n);
  const float medTrough = smallMedian(diurnalTroughHist[idx], n);

  diurnalHabitPct[idx] = isfinite(medAmp) ? medAmp : 0.0f;
  diurnalRatio[idx]    = (diurnalHabitPct[idx] > 0.0f) ? (ampPct / diurnalHabitPct[idx]) : 0.0f;
  diurnalHistoryDirty  = true;
  // Known limit, stated rather than hidden: the median includes the day just
  // pushed, and it is only DIURNAL_HISTORY_DAYS long. A trough that ratchets
  // up SLOWLY enough drags the median along with it and never trips the
  // threshold. That slow case is what the 2500-sample baseline and stressPct
  // are for; this number is for the fast one, over days rather than weeks.
  troughRisePct[idx]   = (isfinite(medTrough) && medTrough > 0.0f)
                           ? ((troughOhms - medTrough) / medTrough) * 100.0f
                           : NAN;
}

static inline bool diurnalReady(uint8_t idx) {
  return idx < MAX_PLANTS && diurnalHistCount[idx] >= DIURNAL_MIN_DAYS;
}

// --- Fleet normalisation -------------------------------------------
//
// Every plant on this device shares one instrument, one excitation, one
// ambient temperature and one afternoon. When they all rise together, that is
// the SHARED cause -- gain drift, a hot day, a supply sag -- and it says
// nothing about any individual plant. When one rises and the others do not,
// that is the plant.
//
// So the fleet's own median departure from baseline is subtracted from each
// plant's. What remains is the part of the signal that belongs to that plant
// alone. This is the same trick the reference resistor plays for instrument
// gain, except that it also cancels the weather, which no resistor can.
//
// Four rules keep it honest:
//
//   * The MEDIAN, not the mean. With three or four contributors, one sick
//     plant would drag a mean toward itself and so subtract a share of its
//     own illness -- the failure mode that matters most here.
//   * The reference node never votes. It is a resistor: it does not respond
//     to a hot afternoon, so including it would pull the common mode toward
//     zero and leave real environmental swing inside every plant's score.
//   * A plant votes only once its own baseline is established and its last
//     reading is recent, so a pulled probe cannot vote with a stale number.
//   * Below quorum there is no common mode to estimate and the fields are
//     published as null. A fleet of one cannot separate the plant from the
//     weather, and pretending otherwise is exactly the kind of plausible
//     fiction this project has already had to delete from the dashboard.
#define FLEET_MIN_QUORUM    3
#define FLEET_STALE_MS      600000UL   // 10 min: older than this does not vote

float   fleetCommonPct = NAN;          // shared movement, % from baseline
float   fleetRelPct[MAX_PLANTS] = {};  // this plant with the shared part removed
bool    fleetRelValid[MAX_PLANTS] = {};
uint8_t fleetQuorum = 0;

// Stress and novelty both live in arrays that start at 0.0f -- and 0.0f is
// finite, so `isfinite(x) ? x : null` published "0.00 % stress" and "0.00
// sigma novelty" on a device that had not yet taken a single reading. Both
// numbers are plausible, both mean "perfectly normal", and both were wrong:
// the same null-as-zero trap that put a temperature of zero on the dashboard.
//
// isfinite() cannot tell "0 because nothing has happened" from "0 because it
// really is zero", and 0 IS a legitimate value for both. So gate on the
// counter that says whether the number exists at all, not on the value.
static String stressJson(uint8_t n) {
  if (n >= MAX_PLANTS) return String("null");
  if (baselineCount[n] < BASELINE_MIN_SAMPLES) return String("null");
  return isfinite(stressPct[n]) ? String(stressPct[n], 2) : String("null");
}
static String noveltyJson(uint8_t n) {
  if (n >= MAX_PLANTS) return String("null");
  if (mlSamples[n] < ML_MIN_LEARN) return String("null");
  return isfinite(noveltyScore[n]) ? String(noveltyScore[n], 3) : String("null");
}

// The trend fields shared by every JSON surface. One function, so the device
// portal, /data and the offline journal cannot drift apart -- which they have
// before now. Every field is null rather than zero when it is not yet known:
// a quorum of two, or three days of history, has to read as "not yet", never
// as "no change".
static String plantTrendsJson(uint8_t n) {
  String j;
  if (n >= MAX_PLANTS) return j;
  j += ",\"fleet_common_pct\":";
  j += isfinite(fleetCommonPct) ? String(fleetCommonPct, 2) : String("null");
  j += ",\"fleet_quorum\":" + String(fleetQuorum);
  j += ",\"fleet_min_quorum\":" + String(FLEET_MIN_QUORUM);
  j += ",\"fleet_rel_pct\":";
  j += fleetRelValid[n] ? String(fleetRelPct[n], 2) : String("null");
  j += ",\"diurnal_days\":" + String(diurnalHistCount[n]);
  j += ",\"diurnal_days_needed\":" + String(DIURNAL_MIN_DAYS);
  j += ",\"diurnal_rejected_days\":" + String(diurnalRejectedDays[n]);
  j += ",\"diurnal_habit_pct\":";
  j += (diurnalHabitPct[n] > 0.0f) ? String(diurnalHabitPct[n], 2) : String("null");
  j += ",\"diurnal_ratio\":";
  j += (diurnalReady(n) && diurnalRatio[n] > 0.0f) ? String(diurnalRatio[n], 3) : String("null");
  j += ",\"trough_rise_pct\":";
  j += (diurnalReady(n) && isfinite(troughRisePct[n])) ? String(troughRisePct[n], 2) : String("null");
  j += ",\"diurnal_peak_hour\":";
  j += (diurnalSamples[n] > 0) ? String(diurnalMaxHour[n]) : String("null");
  j += ",\"diurnal_trough_hour\":";
  j += (diurnalSamples[n] > 0) ? String(diurnalMinHour[n]) : String("null");
  j += ",\"diurnal_samples_today\":" + String(diurnalSamples[n]);
  j += ",\"diurnal_temp_samples\":" + String(diurnalTempSamples[n]);
  j += ",\"diurnal_amp_tempcorr_pct\":";
  j += (diurnalCorrValid[n] && diurnalAmpCorrPct[n] > 0.0f)
         ? String(diurnalAmpCorrPct[n], 2) : String("null");
  j += ",\"diurnal_thermal_share_pct\":";
  j += (diurnalCorrValid[n] && isfinite(diurnalThermalSharePct[n]))
         ? String(diurnalThermalSharePct[n], 1) : String("null");
  j += ",\"temp_coeff_per_c\":" + String(tempCoeffPerC, 4);
  j += ",\"diurnal_window_partial\":" + String(diurnalWindowPartial[n] ? "true" : "false");
  j += ",\"tz_offset_min\":" + String(cfgTzOffsetMin);
  // Which feature is driving the novelty score. Two small fields, but they
  // are the difference between "novelty 117" and knowing why.
  j += ",\"ml_worst\":";
  {
    const char* w = mlWorstFeatureName(n);
    if (w) { j += "\""; j += w; j += "\""; } else { j += "null"; }
  }
  j += ",\"ml_worst_z\":";
  {
    const float z = mlWorstZOf(n);
    j += isfinite(z) ? String(z, 2) : String("null");
  }
  return j;
}

// Fold a new reading into the baseline and the day's diurnal window.
static void updatePlantTrends(uint8_t idx, float z, float zComp) {
  if (idx >= MAX_PLANTS || !isfinite(z) || z <= 0.0f) return;
  statusObserve(idx, z, zComp);

  // Baseline in log space: impedance spans decades, so a linear mean would be
  // dragged around by the largest excursions.
  if (baselineCount[idx] == 0 || baselineZ[idx] <= 0.0f) {
    baselineZ[idx] = z;
  } else {
    const float oldL = log10f(max(baselineZ[idx], 1.0f));
    const float newL = log10f(max(z, 1.0f));
    baselineZ[idx] = powf(10.0f, oldL + BASELINE_ALPHA * (newL - oldL));
  }
  if (baselineCount[idx] < 0xFFFFFFFFUL) baselineCount[idx]++;

  stressPct[idx] = (baselineCount[idx] >= BASELINE_MIN_SAMPLES && baselineZ[idx] > 0.0f)
    ? ((z - baselineZ[idx]) / baselineZ[idx]) * 100.0f
    : NAN;

  // Diurnal window, keyed on the LOCAL day. Without a synced clock we cannot
  // tell days apart at all, so the window simply keeps accumulating -- better
  // than inventing a boundary.
  if (!networkTimeValid) return;
  const time_t nowUtc = time(nullptr);
  const uint32_t day  = localDayNumber(nowUtc);
  const uint8_t  hour = localHourOf(nowUtc);

  if (diurnalDay[idx] != day) {
    // Close the day that just ended, but only if it looks like a rhythm.
    if (diurnalDay[idx] != 0 && diurnalSamples[idx] >= DIURNAL_MIN_SAMPLES
        && diurnalMin[idx] > 0.0f && diurnalMax[idx] > diurnalMin[idx]) {
      const bool phaseOk = diurnalHourIsPeak(diurnalMaxHour[idx])
                        && diurnalHourIsTrough(diurnalMinHour[idx]);
      const bool wholeDay = (diurnalStartHour[idx] <= DIURNAL_MAX_START_HOUR);
      if (phaseOk && wholeDay) {
        const float amp = ((diurnalMax[idx] - diurnalMin[idx]) / diurnalMin[idx]) * 100.0f;
        diurnalAmpPct[idx] = amp;
        diurnalPushDay(idx, amp, diurnalMin[idx]);

        // The same swing with temperature normalised out. Only meaningful if
        // MOST of the day carried a temperature -- a correction applied to a
        // tenth of the readings would be worse than none, because it would
        // shrink the amplitude for a reason that has nothing to do with heat.
        const bool tempCoverage = (diurnalSamples[idx] > 0) &&
          ((uint32_t)diurnalTempSamples[idx] * 4UL >= (uint32_t)diurnalSamples[idx] * 3UL);
        if (tempCoverage && diurnalMinC[idx] > 0.0f && diurnalMaxC[idx] > diurnalMinC[idx]) {
          const float ampC = ((diurnalMaxC[idx] - diurnalMinC[idx]) / diurnalMinC[idx]) * 100.0f;
          diurnalAmpCorrPct[idx] = ampC;
          diurnalThermalSharePct[idx] = (amp > 0.0f)
            ? constrain((1.0f - ampC / amp) * 100.0f, -200.0f, 200.0f) : NAN;
          diurnalCorrValid[idx] = true;
        } else {
          diurnalAmpCorrPct[idx] = 0.0f;
          diurnalThermalSharePct[idx] = NAN;
          diurnalCorrValid[idx] = false;
        }
      } else {
        // The extremes sat in the wrong places, so whatever produced them was
        // not the day/night cycle. Say nothing rather than something wrong.
        if (diurnalRejectedDays[idx] < 0xFF) diurnalRejectedDays[idx]++;
      }
    }
    diurnalDay[idx]     = day;
    diurnalMin[idx]     = z;
    diurnalMax[idx]     = z;
    diurnalMinC[idx]    = zComp;
    diurnalMaxC[idx]    = zComp;
    diurnalTempSamples[idx] = isfinite(zComp) ? 1 : 0;
    diurnalMinHour[idx] = hour;
    diurnalMaxHour[idx] = hour;
    diurnalSamples[idx] = 1;
    diurnalStartHour[idx] = hour;
    diurnalWindowPartial[idx] = (hour > DIURNAL_MAX_START_HOUR);
  } else {
    if (z < diurnalMin[idx] || diurnalMin[idx] <= 0.0f) {
      diurnalMin[idx] = z; diurnalMinHour[idx] = hour;
    }
    if (z > diurnalMax[idx]) {
      diurnalMax[idx] = z; diurnalMaxHour[idx] = hour;
    }
    if (isfinite(zComp)) {
      if (!isfinite(diurnalMinC[idx]) || zComp < diurnalMinC[idx]) diurnalMinC[idx] = zComp;
      if (!isfinite(diurnalMaxC[idx]) || zComp > diurnalMaxC[idx]) diurnalMaxC[idx] = zComp;
      if (diurnalTempSamples[idx] < 0xFFFF) diurnalTempSamples[idx]++;
    }
    if (diurnalSamples[idx] < 0xFFFF) diurnalSamples[idx]++;
  }
}

// --- Calibration transfer-function model ------------------------
//
// The original resolver only ever interpolated log-linearly between the two
// bracketing anchors. That assumes R is exponential in Vpp, which is not what
// a resistive front end does, so any resistance BETWEEN captured points could
// be 10-20 % out even with a perfect calibration capture.
//
// Instead, fit the actual transfer function to every captured point. Three
// candidate shapes are tried and the one that reproduces the calibration set
// most closely wins:
//
//   PMODEL_DIVIDER  Vpp = K*R/(Rs+R)     divider: sense element to ground
//                   linearised as 1/V = (Rs/K)*(1/R) + 1/K
//
//   NOTE: do NOT add a separate "divider with 330k bias loading" model. It is
//   mathematically identical to this one. The bias resistor contributes a
//   CONSTANT 1/Rbias term to x, which shifts only the fitted intercept and
//   leaves the slope untouched, so this two-parameter fit already absorbs the
//   loading exactly. Verified by simulation: predictions agreed to the ohm
//   from 1 k to 220 k. This was tried and removed.
//   PMODEL_SERIES   Vpp = K/(R+Rs)       current-sense / transimpedance shape
//                   linearised as 1/V = (1/K)*R + Rs/K
//   PMODEL_POWER    Vpp = A*R^p          catch-all for compressive front ends
//                   linearised as log10(V) = p*log10(R) + log10(A)
//
//   PMODEL_LINEAR   Vpp = A*R + B        a CURRENT source across the unknown
//                   already linear; fitted directly as V against R
//
// PMODEL_LINEAR is what a Howland current pump produces, and it is the whole
// reason to build one. Drive the tissue from a constant current I and the
// measured voltage is V = I*Z: the slope dV/dR = A is the SAME at every
// resistance. The divider the instrument uses today has
//
//     dV/dR = K*Rs/(Rs+R)^2
//
// which collapses as R rises -- at 100 k with Rs = 25 k the front end moves
// about 16x less per ohm than it does at 10 k. That is why a 7.2 % gain drift
// showed up as a 9.1 % resistance error, and why the high-value calibration
// points are the noisy ones. A current source removes the collapse instead of
// correcting for it.
//
// Nothing switches modes: the fitter tries all four shapes and picks whichever
// reproduces the calibration set best. Build the Howland pump, recapture the
// points, and PMODEL_LINEAR will simply start winning on its own.
//
// Each linearisation is an ordinary least-squares straight-line fit, so this
// is cheap, deterministic and needs no iterative solver.
//
// Fitting the real curve rather than guessing between points is what makes an
// UNCALIBRATED resistance land close to its true value, and it also gives an
// honest goodness-of-fit number (RMS error in %) that tells you whether your
// calibration set is actually any good.

#define PRECISION_MODEL_MIN_POINTS      3
#define PRECISION_MODEL_MAX_RMS_PCT  15.0f   // worse than this: do not trust it
#define PRECISION_ANCHOR_MODEL_AGREE  0.08f  // |log10(Rmodel/Ranchor)| ~ +/-20 %

uint8_t precisionModelKind[MAX_PLANTS]   = {};
float   precisionModelA[MAX_PLANTS]      = {};   // K, or A for the power law
float   precisionModelB[MAX_PLANTS]      = {};   // Rs, or p for the power law
float   precisionModelRmsPct[MAX_PLANTS] = {};
uint8_t precisionModelPoints[MAX_PLANTS] = {};

const char* precisionModelName(uint8_t kind) {
  switch (kind) {
    case PMODEL_DIVIDER: return "divider";
    case PMODEL_SERIES:  return "series";
    case PMODEL_POWER:   return "power";
    case PMODEL_LINEAR:  return "linear";
    default:             return "none";
  }
}

// Normalise a resistance to TEMP_REFERENCE_C. Returns the input unchanged
// when no temperature is available, never a guess.
static float temperatureCompensate(float ohms) {
  if (!isfinite(ohms) || ohms <= 0.0f) return ohms;
  if (!isfinite(currentTemperatureC))  return ohms;
  const float dT = currentTemperatureC - TEMP_REFERENCE_C;
  const float factor = 1.0f + (tempCoeffPerC * dT);
  if (factor < 0.2f || factor > 5.0f) return ohms;   // implausible; refuse
  return ohms * factor;
}

// A reference node is only useful once it has a baseline to be compared to,
// and only while the live window still matches the one it was captured at.
static inline bool driftWindowMatches() {
  return driftRefBaseWindowMs != 0 && driftRefBaseWindowMs == cfgFastWindowMs;
}
static inline bool driftActive() {
  return driftRefNode < MAX_PLANTS && driftRefBaseVpp > 0.0f && driftWindowMatches();
}

// Fold one reference measurement into the running gain estimate.
static void driftObserveReference(float vppMv, float qualityPct) {
  if (!driftActive() || !isfinite(vppMv) || vppMv <= 0.0f) return;
  // Refuse anything measured while the channel is still recovering, or whose
  // waveform was not clean enough to trust in the first place.
  if ((int32_t)(millis() - driftSettleUntilMs) < 0) return;
  if (!(qualityPct >= DRIFT_MIN_QUALITY)) return;
  const float k = driftRefBaseVpp / vppMv;
  driftGainRaw = k;
  // Refuse a correction big enough to mean something else has broken -- the
  // reference unplugged, a shorted probe, the wrong node selected. Silently
  // scaling every plant by 1.5x would be far worse than not correcting at all.
  if (!isfinite(k) || k < DRIFT_GAIN_MIN || k > DRIFT_GAIN_MAX) {
    driftRefRejected = true;
    return;
  }
  driftRefRejected = false;
  driftGain += DRIFT_GAIN_ALPHA * (k - driftGain);
  driftUpdates++;
  driftLastUpdateMs = millis();
}

// Pull a plant's Vpp back into the gain regime its calibration was captured
// in. The reference node is never corrected: it is the ruler, and correcting
// the ruler by its own reading would make the loop circular and the gain
// would converge to 1 while the instrument carried on drifting.
static inline float driftCorrectVpp(uint8_t plantIdx, float vppMv) {
  if (!driftActive() || plantIdx == driftRefNode) return vppMv;
  if (!isfinite(vppMv) || vppMv <= 0.0f) return vppMv;
  return vppMv * driftGain;
}

// Track the slow baseline and express how far the current reading has walked
// away from it. Called once per accepted measurement.
static void updateElectrodeDrift(uint8_t plantIdx, float ohms, float qualityPct) {
  if (plantIdx >= MAX_PLANTS || !isfinite(ohms) || ohms <= 0.0f) return;

  if (electrodeSampleCount[plantIdx] == 0 || electrodeBaselineZ[plantIdx] <= 0.0f) {
    electrodeBaselineZ[plantIdx] = ohms;
  } else {
    // Averaged in log space, because impedance spans decades and a linear
    // mean would be dominated by the largest excursions.
    const float oldLog = log10f(max(electrodeBaselineZ[plantIdx], 1.0f));
    const float newLog = log10f(max(ohms, 1.0f));
    electrodeBaselineZ[plantIdx] =
      powf(10.0f, oldLog + ELECTRODE_BASELINE_ALPHA * (newLog - oldLog));
  }

  if (electrodeSampleCount[plantIdx] < 0xFFFFFFFFUL) electrodeSampleCount[plantIdx]++;

  const float base = electrodeBaselineZ[plantIdx];
  electrodeDriftPct[plantIdx] =
    (base > 0.0f) ? ((ohms - base) / base) * 100.0f : 0.0f;

  // Contact quality blends waveform quality with drift magnitude. A clean
  // waveform on a slowly detaching electrode still deserves a low score.
  const float driftPenalty = constrain(fabsf(electrodeDriftPct[plantIdx]) * 1.5f, 0.0f, 60.0f);
  contactQualityPct[plantIdx] =
    constrain(constrain(qualityPct, 0.0f, 100.0f) - driftPenalty, 0.0f, 100.0f);
}

// Propagate measurement noise into an uncertainty on the reported resistance.
//
// On a log-interpolated segment between anchors (v0,R0) and (v1,R1):
//     log10(R) = log10(R0) + f*(log10(R1) - log10(R0)),  f = (v-v0)/(v1-v0)
//     d(log10 R)/dv = (log10(R1) - log10(R0)) / (v1 - v0)
//     sigma_R       = R * ln(10) * |d(log10 R)/dv| * sigma_v
//
// The practical consequence: a sparse or flat stretch of the curve has a large
// |dR/dv| and therefore a large sigma, which is exactly the region where a
// confident-looking number is least trustworthy.
//
// Declared here and defined after the anchor helpers it depends on.
static void precisionComputeSigma(uint8_t plantIdx, float vppMv,
                                  float noiseMv, float resolvedOhms);

// Reset drift tracking. Used when a node is recalibrated or re-clipped, where
// the previous baseline no longer describes the same electrical path.
static void resetElectrodeTracking(uint8_t plantIdx) {
  if (plantIdx >= MAX_PLANTS) return;
  electrodeBaselineZ[plantIdx] = 0.0f;
  electrodeDriftPct[plantIdx] = 0.0f;
  contactQualityPct[plantIdx] = 0.0f;
  electrodeSampleCount[plantIdx] = 0;
}

// Reference ladder, matched to the AFE_RREF_OHMS = 10 k series reference.
//
// The divider gives V/K = Rx / (Rref + Rx), so what a reference is WORTH to the
// fit depends entirely on where it sits relative to 10 k:
//
//   Rx      V/K      useful?
//   1       0.0001   0.06 mV -- below PRECISION_MIN_VPP_MV, can never capture
//   10      0.001    0.56 mV -- barely above the noise floor
//   1 k     0.091    good
//   10 k    0.500    best -- steepest part of the curve
//   100 k   0.909    good
//   1 M     0.990    flat; separated from 680 k by 0.5 % of K
//
// So the old 1 R and 10 R entries were dead slots, and 50 k / 75 k are not E12
// values anyone is likely to own (50 k is not even E24). This ladder is pure
// E12 from 100 R to 1 M, deliberately dense between 1 k and 100 k where the
// divider is most sensitive and where plant tissue actually sits.
const float precisionOhms[PRECISION_POINTS] = {
     100.0f,    220.0f,    330.0f,    470.0f,    680.0f,
    1000.0f,   1500.0f,   2200.0f,   3300.0f,   4700.0f,  6800.0f,
   10000.0f,  15000.0f,  22000.0f,  33000.0f,  47000.0f, 68000.0f,
  100000.0f, 150000.0f, 220000.0f, 330000.0f, 470000.0f, 680000.0f, 1000000.0f
};

// Stored as normalized Vpp in millivolts. Because the firmware converts ADC
// counts using the active PGA's actual LSB size, calibration survives gain
// changes while still using the full ADS1115 dynamic range.
float precisionVppMv[MAX_PLANTS][PRECISION_POINTS] = {};
float precisionFilteredZ[MAX_PLANTS] = {};
float precisionLastVpp[MAX_PLANTS] = {};
float precisionNoiseMv[MAX_PLANTS] = {};
float precisionQuality[MAX_PLANTS] = {};
uint8_t precisionCalibrationCount[MAX_PLANTS] = {};
uint8_t precisionGainIndex[MAX_PLANTS] = {};
uint32_t precisionLastMeasureMs[MAX_PLANTS] = {};
uint32_t precisionLastMeasureWallMs[MAX_PLANTS] = {};
uint32_t precisionMeasurementSequence[MAX_PLANTS] = {};
uint32_t precisionLastDurationMs[MAX_PLANTS] = {};
int16_t precisionLastRawVppCounts[MAX_PLANTS] = {};
float precisionLastLowMv[MAX_PLANTS] = {};
float precisionLastHighMv[MAX_PLANTS] = {};

// Electrode DC. Two metal needles in wet tissue form a small cell; its steady
// voltage is amplified with the signal and can pin the AD620 output near a
// rail (measured 18-20 Nov 2026: about 1.45 V above mid-rail, no swing at all,
// every reading rejected for a day). dcMv is A0 minus the mid-rail, so the
// centre of the last waveform is the offset at the amplifier output.
#define AFE_DC_SATURATION_MV 900.0f
static bool afeElectrodeDc(uint8_t i, float &offMv) {
  offMv = NAN;
  if (i >= MAX_PLANTS) return false;
  const float lo = precisionLastLowMv[i], hi = precisionLastHighMv[i];
  if (!isfinite(lo) || !isfinite(hi) || (lo == 0.0f && hi == 0.0f)) return false;
  offMv = 0.5f * (lo + hi);
  return fabsf(offMv) > AFE_DC_SATURATION_MV;
}
// Short machine-readable state for the cloud: "ok", "no_valid_reading" or
// "electrode_dc". Set by the upload path, sent with the heartbeat.
String deviceStatusCode = "starting";
float  deviceAfeOffsetMv = NAN;
// Main-loop liveness, watched from the cloud task on the other core.
volatile uint32_t loopAliveMs = 0;
#define LOOP_STALL_RESTART_MS 600000UL   // 10 min: longer than any console job
String bootRestartWhy = "";              // set if the last restart was ours
float precisionLastSignalMv[MAX_PLANTS] = {};
float precisionLastDisplayZ[MAX_PLANTS] = {};
float precisionLastDisplayVpp[MAX_PLANTS] = {};
float precisionLastDisplayQuality[MAX_PLANTS] = {};
float precisionLastDisplayNoise[MAX_PLANTS] = {};
float precisionLastMatchedOhms[MAX_PLANTS] = {};
float precisionLastMatchErrorPct[MAX_PLANTS] = {};
float precisionRHistory[MAX_PLANTS][3] = {};
uint8_t precisionRHistoryCount[MAX_PLANTS] = {};
// Bumped to 8 when the reference ladder was re-spaced: calibration points are
// stored in NVS by SLOT INDEX, so a changed index->ohms mapping would silently
// re-label every stored point (old slot 8 was 10 k, new slot 8 is 3.3 k).
// loadPrecisionCalibration() discards everything when this does not match.
uint32_t precisionCalibrationVersion = 9;   // 9: primary frequency moved to 30 Hz


// These fields are appended to PlantChannel so old initialization remains valid.

// Global Logging Buffer
struct LocalLogEntry {
  uint32_t timestampSec;
  uint8_t plantIdx;
  float zValue;
  float cmValue;
  float anomalyScore;
};

#define LOCAL_LOG_CAPACITY 8
LocalLogEntry localLogs[LOCAL_LOG_CAPACITY];
uint8_t localLogHead = 0;
uint8_t localLogCount = 0;

const char USER_BASE64_LOGO[] PROGMEM = "";

// -------------------------------------------------------------
// Web Dashboard HTML, CSS & Application Engine (Full Original)
// -------------------------------------------------------------
// -------------------------------------------------------------
// Local device portal (served at 192.168.4.1 and on the LAN)
//
// Deliberately small and dependency-free. This is a FIELD interface:
// it is opened on a phone over the device's own access point, often
// with no internet at all, so it ships no fonts, no frameworks and no
// external requests. Everything it needs is in this one string.
//
// Its job is narrow: show the pairing codes, show what the probes are
// reading right now, capture calibration references, join a network,
// and report how much data is waiting to upload.
// -------------------------------------------------------------
const char HTML_PAGE[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<title>Plantae Device</title>
<style>
/* =========================================================================
   PLANTAE DEVICE CONSOLE
   Design system mirrored from the Plantae Cloud dashboard so the two read as
   one product. Same emerald palette, radii, shadows, weights and motion.
   Two deliberate departures, both forced by where this page runs:
     1. No webfont. The device serves this over its own access point with no
        internet, so Plus Jakarta Sans cannot load. The system stack below
        keeps the cloud's heavy 800/900 weights, which carry most of the
        visual identity.
     2. A "Device" ribbon instead of the cloud's promo ribbon -- same
        gradient, different job: it tells you at a glance that you are on the
        hardware itself and not looking at the fleet.
   ========================================================================= */
:root{
 /* Emerald / mint -- identical values to the cloud dashboard */
 --accent:#059669;--accent-hover:#047857;--accent-soft:#10b981;--accent-light:#34d399;
 --glow:rgba(16,185,129,.22);--subtle:rgba(16,185,129,.08);
 /* Canvas & surfaces */
 --bg:#f8fafc;--surface:#fff;--sunken:#f0fdf4;--line:#e2e8f0;--line2:#cbd5e1;
 --line-hover:rgba(16,185,129,.4);
 /* Type */
 --ink:#0f172a;--title:#064e3b;--ink2:#475569;--ink3:#64748b;
 /* Status */
 --ok:#10b981;--warn:#f59e0b;--bad:#ef4444;
 /* Geometry & motion */
 --r-sm:8px;--r-md:14px;--r-lg:24px;--r-full:9999px;
 --shadow:0 10px 30px -10px rgba(5,150,105,.08),0 1px 3px rgba(0,0,0,.02);
 --shadow-hi:0 20px 40px -15px rgba(5,150,105,.16);
 --ease:all .25s cubic-bezier(.16,1,.3,1);
 --sans:"Segoe UI Variable Display","Segoe UI",-apple-system,BlinkMacSystemFont,Roboto,"Helvetica Neue",sans-serif;
 --mono:ui-monospace,"Cascadia Mono",SFMono-Regular,Menlo,Consolas,monospace;
}
*{box-sizing:border-box;margin:0;padding:0;-webkit-tap-highlight-color:transparent}
body{background:var(--bg);color:var(--ink);font:400 15px/1.55 var(--sans);
     -webkit-font-smoothing:antialiased;padding-bottom:48px}
button,input,select{font:inherit;color:inherit}
button{cursor:pointer;background:none;border:none}
.num{font-family:var(--mono);font-variant-numeric:tabular-nums;letter-spacing:-.02em}
.wrap{max-width:760px;margin:0 auto;padding:0 16px}
@media(min-width:900px){
  .wrap{max-width:1080px;padding:0 24px}
  .cols{display:grid;grid-template-columns:1fr 1fr;gap:14px;align-items:start}
  .cols>.card{margin-bottom:0}
  h2{font-size:1.45rem}
}
@media(min-width:1400px){ .wrap{max-width:1220px} }
@media(pointer:coarse){ .btn,nav button{min-height:46px} .f input,.f select{min-height:46px} }
@media(prefers-reduced-motion:reduce){ *{transition-duration:.01ms!important;animation:none!important} }

/* --- Purpose ribbon. Cloud gradient, device-specific message. ----------- */
.ribbon{background:linear-gradient(90deg,#064e3b 0%,#065f46 50%,#047857 100%);
        color:#ecfdf5;padding:8px 16px;text-align:center;font-size:.76rem;font-weight:600;
        letter-spacing:.3px;display:flex;justify-content:center;align-items:center;gap:8px;
        flex-wrap:wrap;position:relative;z-index:101}
.ribbon b{background:rgba(255,255,255,.18);padding:2px 8px;border-radius:var(--r-full);
          font-weight:800;text-transform:uppercase;font-size:.66rem;letter-spacing:.5px}

/* --- Floating glass header, matching the cloud navbar ------------------- */
header{position:sticky;top:0;z-index:100;padding:12px 0 4px;
       background:linear-gradient(var(--bg) 70%,rgba(248,250,252,0))}
.hd{background:rgba(255,255,255,.88);backdrop-filter:blur(14px);
    border:1px solid var(--line);border-radius:var(--r-full);padding:8px 18px;
    display:flex;justify-content:space-between;align-items:center;gap:10px;box-shadow:var(--shadow)}
.brand{display:flex;align-items:center;gap:10px;min-width:0}
.warmbar{display:flex;flex-direction:column;gap:3px;margin:12px 0 0;padding:11px 16px;border:1px solid #fcd34d;background:#fffbeb;border-radius:14px;color:#78350f;font-size:.78rem;line-height:1.45}
.warmbar b{font-weight:800}
.stword{font-size:1.9rem;font-weight:900;line-height:1.15;margin-top:4px}
.stword.good{color:#059669}.stword.warn{color:#b45309}.stword.bad{color:#dc2626}.stword.idle{color:var(--ink3)}
.staction{font-weight:700;margin-top:6px}
.warmact{display:flex;align-items:center;gap:12px;flex-wrap:wrap;margin-top:8px}
.warmact .btn{padding:7px 14px;font-size:.78rem}
#warmNow{font-weight:700}
.trend{display:block;width:100%;height:210px}
.fx{font-family:ui-monospace,Menlo,Consolas,monospace;font-size:.84rem;line-height:1.5;padding:10px 12px;margin:6px 0 4px;border:1px solid var(--line,#e2e8f0);border-radius:10px;overflow-x:auto;white-space:nowrap}
.fxnow{font-size:.78rem;color:var(--ink3);margin-bottom:12px}
.teleBar{border-color:#fca5a5;background:#fef2f2;color:#7f1d1d}
.mk{width:36px;height:36px;display:grid;place-items:center;flex:none}
.mk svg{width:36px;height:36px;display:block}
.hd b{font-size:1.15rem;font-weight:900;color:var(--title);letter-spacing:-.5px}
.hd .sub{font-style:normal;font-size:.64rem;font-weight:800;text-transform:uppercase;
         letter-spacing:.8px;color:var(--accent);background:var(--sunken);
         border:1px solid #a7f3d0;padding:3px 8px;border-radius:var(--r-full)}
.hd .st{font-size:.74rem;font-weight:700;color:var(--ink3);display:flex;align-items:center;gap:7px;
        white-space:nowrap}
.dot{width:7px;height:7px;border-radius:50%;background:#cbd5e1;flex:none}
.dot.on{background:var(--accent-light);box-shadow:0 0 10px var(--accent-light);
        animation:pulse 1.5s infinite alternate}
@keyframes pulse{from{opacity:.45;transform:scale(.85)}to{opacity:1;transform:scale(1.2)}}

/* --- Pill navigation ---------------------------------------------------- */
nav{display:flex;gap:4px;overflow-x:auto;padding:10px 0 4px;scrollbar-width:none;
    -webkit-overflow-scrolling:touch}
nav::-webkit-scrollbar{display:none}
nav button{flex:0 0 auto;padding:8px 15px;border-radius:var(--r-full);font-size:.82rem;
           font-weight:700;color:var(--ink3);min-height:42px;white-space:nowrap;transition:var(--ease)}
nav button:hover{color:var(--accent);background:var(--subtle)}
nav button.on{background:var(--accent);color:#fff;box-shadow:0 2px 10px var(--glow)}

/* --- Cards & headings --------------------------------------------------- */
.card{background:var(--surface);border:1px solid var(--line);border-radius:var(--r-lg);
      padding:22px;margin-bottom:14px;box-shadow:var(--shadow)}
.eyebrow{font-size:.7rem;font-weight:800;letter-spacing:.6px;text-transform:uppercase;
         color:var(--ink3);margin-bottom:14px}
h2{font-size:1.3rem;font-weight:900;color:var(--title);letter-spacing:-.5px;margin:20px 0 10px}
.view{display:none}.view.on{display:block}
.note{font-size:.82rem;color:var(--ink3);line-height:1.6}
.note b{color:var(--ink2);font-weight:700}

/* --- Buttons ------------------------------------------------------------ */
.btn{display:inline-flex;align-items:center;justify-content:center;gap:7px;padding:10px 18px;
     border-radius:var(--r-full);font-weight:700;font-size:.82rem;border:1px solid var(--line);
     background:var(--surface);color:var(--ink);min-height:44px;transition:var(--ease)}
.btn:hover{border-color:var(--accent);color:var(--accent);transform:translateY(-1px)}
.btn:active{transform:translateY(0)}
.btn.p{background:var(--accent);border-color:var(--accent);color:#fff;box-shadow:0 2px 10px var(--glow)}
.btn.p:hover{background:var(--accent-hover);border-color:var(--accent-hover);color:#fff}
.btn.bad{color:var(--bad);border-color:rgba(239,68,68,.3)}
.btn.bad:hover{color:var(--bad);border-color:var(--bad)}
.btn:disabled{opacity:.5;transform:none;cursor:default}

/* --- Form fields -------------------------------------------------------- */
.row{display:flex;gap:10px;flex-wrap:wrap;align-items:flex-end}
.row>.f{flex:1;min-width:140px}
.f{display:flex;flex-direction:column;gap:6px}
.f label{font-size:.7rem;font-weight:800;letter-spacing:.6px;text-transform:uppercase;color:var(--ink3)}
.f input,.f select{padding:11px 13px;border:1px solid var(--line);border-radius:var(--r-sm);
                   background:var(--surface);width:100%;min-height:44px;transition:var(--ease)}
.f input:focus,.f select:focus{outline:none;border-color:var(--accent);box-shadow:0 0 0 3px var(--subtle)}

/* --- Pairing ------------------------------------------------------------ */
.pair{background:linear-gradient(135deg,#fff 0%,var(--sunken) 100%);
      border:1.5px dashed var(--line-hover)}
.code{background:var(--surface);border:1px solid var(--line);border-radius:var(--r-md);
      padding:15px;margin-bottom:11px}
.code .k{font-size:.68rem;font-weight:800;letter-spacing:.6px;text-transform:uppercase;
         color:var(--ink3);margin-bottom:7px}
.code .v{font-family:var(--mono);font-size:1.02rem;font-weight:700;word-break:break-all;
         color:var(--title);letter-spacing:-.01em}
.code .a{margin-top:12px;display:flex;gap:8px}
.masked{opacity:.55}

/* --- Metric tiles: mint spine, exactly like the cloud metric-card -------- */
.grid{display:grid;gap:14px;grid-template-columns:repeat(auto-fit,minmax(160px,1fr))}
.stat{position:relative;border:1px solid var(--line);border-radius:var(--r-md);padding:18px;
      background:var(--surface);box-shadow:var(--shadow);overflow:hidden}
.stat::before{content:"";position:absolute;left:0;top:0;bottom:0;width:4px;background:var(--accent-soft)}
.stat .k{font-size:.7rem;font-weight:800;letter-spacing:.6px;text-transform:uppercase;color:var(--ink3)}
.stat .v{font-size:1.7rem;font-weight:900;color:var(--title);letter-spacing:-.5px;
         line-height:1.1;margin-top:6px}
.stat .v u{text-decoration:none;font-size:.72rem;font-weight:700;color:var(--ink3);margin-left:3px}
.stat .s{font-size:.75rem;color:var(--ink3);margin-top:5px;font-weight:500}

.spark{display:block;width:100%;height:34px;margin:6px 0 2px}
.bar{height:7px;border-radius:var(--r-full);background:var(--line);overflow:hidden;margin:10px 0 6px}
.bar i{display:block;height:100%;background:linear-gradient(90deg,var(--accent),var(--accent-light));
       border-radius:var(--r-full);transition:width .5s cubic-bezier(.16,1,.3,1)}

/* --- Chips -------------------------------------------------------------- */
.tag{display:inline-block;padding:3px 10px;border-radius:var(--r-full);font-size:.7rem;
     font-weight:800;text-transform:uppercase;background:#f1f5f9;color:var(--ink2)}
.tag.ok{background:#ecfdf5;color:var(--accent)}
.tag.bad{background:#fef2f2;color:#dc2626}
.tag.warn{background:#fffbeb;color:#92400e}

/* --- Tables ------------------------------------------------------------- */
table{width:100%;border-collapse:collapse;font-size:.84rem}
td{padding:10px 4px;border-bottom:1px solid var(--line)}
tr:last-child td{border-bottom:none}
td:first-child{color:var(--ink3);font-weight:500}
td:last-child{text-align:right;font-family:var(--mono);font-weight:600;color:var(--ink)}

/* --- Banners ------------------------------------------------------------ */
.msg{border-radius:var(--r-md);padding:15px 18px;font-size:.86rem;line-height:1.55;
     margin-bottom:14px;display:none;border:1px solid}
.msg.on{display:block}
.msg.ok{background:#f0fdf4;border-color:#a7f3d0;color:#065f46}
.msg.bad{background:#fef2f2;border-color:#fecaca;color:#991b1b}
.msg.warn{background:#fffbeb;border-color:#fde68a;color:#92400e}

/* --- Wi-Fi list --------------------------------------------------------- */
.net{display:flex;justify-content:space-between;align-items:center;padding:13px 4px;
     border-bottom:1px solid var(--line);gap:10px}
.net:last-child{border-bottom:none}
.net .n{font-weight:700;font-size:.88rem;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.net .m{font-size:.72rem;color:var(--ink3);font-weight:500}

/* --- Crop library ------------------------------------------------------- */
.cropgrid{display:grid;gap:14px;grid-template-columns:1fr}
@media(min-width:640px){.cropgrid{grid-template-columns:1fr 1fr}}
@media(min-width:1040px){.cropgrid{grid-template-columns:repeat(3,1fr)}}
.crop{border:1px solid var(--line);border-radius:var(--r-lg);padding:18px;background:var(--surface);
      display:flex;flex-direction:column;box-shadow:var(--shadow);transition:var(--ease)}
.crop:hover{border-color:var(--line-hover);box-shadow:var(--shadow-hi);transform:translateY(-2px)}
.crop.assigned{border-color:var(--accent);background:var(--sunken);box-shadow:0 0 0 2px var(--glow)}
.crop .top{display:flex;gap:12px;align-items:flex-start;margin-bottom:12px}
.crop .ico{width:44px;height:44px;border-radius:var(--r-md);background:var(--sunken);
           border:1px solid #a7f3d0;display:grid;place-items:center;font-size:1.3rem;flex:none}
.crop h3{font-size:1rem;font-weight:900;color:var(--title);letter-spacing:-.3px;line-height:1.25}
.crop .sci{font-size:.75rem;color:var(--ink3);font-style:italic}
.crop .meta{display:flex;gap:6px;flex-wrap:wrap;margin-bottom:12px}
.zone{background:var(--sunken);border:1px solid #a7f3d0;border-radius:var(--r-md);
      padding:12px 14px;margin-bottom:12px}
.zone .zl{font-size:.64rem;font-weight:800;letter-spacing:.8px;text-transform:uppercase;
          color:var(--ink3);margin-bottom:5px}
.zone .zv{font-size:1rem;font-weight:900;color:var(--accent);letter-spacing:-.2px}
.zone .zs{font-size:.72rem;color:var(--ink3);margin-top:4px}
.setrow{display:grid;gap:8px;grid-template-columns:repeat(auto-fit,minmax(88px,1fr));margin-top:auto}
.setrow .btn{padding:9px 8px;font-size:.78rem;min-height:40px}
.dztoggle{font-size:.78rem;font-weight:800;color:var(--accent);padding:8px 0;text-align:left;
          transition:var(--ease)}
.dztoggle:hover{color:var(--accent-hover)}
.dz{border-left:2px solid #a7f3d0;padding:10px 0 10px 14px;margin-top:10px}
.dz h4{font-size:.86rem;font-weight:800;color:var(--title)}
.dz .pth{font-size:.73rem;color:var(--ink3);font-style:italic;margin-bottom:6px}
.dz p{font-size:.8rem;color:var(--ink2);line-height:1.55;margin-bottom:5px}
.dz .tl{font-size:.78rem;color:#065f46;background:var(--sunken);border:1px solid #a7f3d0;
        border-radius:var(--r-sm);padding:8px 10px;margin-top:7px}
.search{width:100%;padding:12px 15px;border:1px solid var(--line);border-radius:var(--r-full);
        min-height:46px;margin-bottom:12px;background:var(--surface);transition:var(--ease)}
.search:focus{outline:none;border-color:var(--accent);box-shadow:0 0 0 3px var(--subtle)}
.chips{display:flex;gap:6px;flex-wrap:wrap;margin-bottom:14px}
.chip{padding:7px 14px;border:1px solid var(--line);border-radius:var(--r-full);font-size:.78rem;
      font-weight:700;color:var(--ink2);min-height:38px;background:var(--surface);transition:var(--ease)}
.chip:hover{border-color:var(--accent);color:var(--accent)}
.chip.on{background:var(--accent);border-color:var(--accent);color:#fff;box-shadow:0 2px 10px var(--glow)}
.assigned{border-color:var(--accent)}

/* --- Toast -------------------------------------------------------------- */
.toast{position:fixed;left:50%;transform:translateX(-50%);bottom:20px;background:var(--ink);
       color:#fff;padding:12px 24px;border-radius:var(--r-full);font-size:.84rem;font-weight:700;
       opacity:0;transition:opacity .25s;pointer-events:none;z-index:9999;
       box-shadow:0 10px 30px rgba(0,0,0,.25);max-width:calc(100vw - 32px)}
.toast.on{opacity:1}

/* --- Dashboard look (matches Plantae HUB): deep green ink, white cards,
   ink buttons and pills, a dark hero card for the answer. -------------- */
:root{--title:#0b2a1f;--ink:#0b2a1f;--line:#e3e9ef;--ink3:#5b6b7a;--bg:#f6f8fa}
.ribbon{background:#0b2a1f;color:#a9d4c3}
.ribbon b{background:rgba(110,231,183,.16);color:#6ee7b7}
header{background:linear-gradient(var(--bg) 70%,rgba(246,248,250,0))}
.hd{border-radius:14px;border-color:rgba(15,23,42,.06);box-shadow:0 6px 24px rgba(11,42,31,.06)}
.hd b{font-weight:800;letter-spacing:-.03em}
nav button{border-radius:8px;font-weight:600;color:#5b6b7a}
nav button:hover{color:#0b2a1f;background:rgba(15,23,42,.04)}
nav button.on{background:#0b2a1f;color:#fff;box-shadow:none}
h2{font-weight:800;letter-spacing:-.03em}
.card,.stat,.crop{border-radius:14px;border-color:#e3e9ef;box-shadow:0 1px 2px rgba(15,23,42,.04)}
.eyebrow,.stat .k,.f label,.code .k{text-transform:none;letter-spacing:0;font-size:.8rem;font-weight:600;color:#5b6b7a}
.btn{border-radius:8px;border-color:#cfd9e2;color:#0b2a1f}
.btn:hover{border-color:#0b2a1f;color:#0b2a1f}
.btn.p{background:#0b2a1f;border-color:#0b2a1f;box-shadow:0 8px 22px rgba(11,42,31,.18)}
.btn.p:hover{background:#12402f;border-color:#12402f}
.chip.on{background:#0b2a1f;border-color:#0b2a1f;box-shadow:none}
.stat::before{display:none}
.stat .v{font-weight:800;font-size:1.85rem;letter-spacing:-.03em}
.pair{background:#fff;border:1px solid #e3e9ef}
.bar i{background:#0b2a1f}
#stCard{border:0;border-radius:20px;padding:26px 28px;color:#d8f3e7;
 background:radial-gradient(700px 300px at 100% 0%,rgba(52,211,153,.22),transparent 60%),
  radial-gradient(500px 260px at 0% 100%,rgba(56,189,248,.16),transparent 60%),#0b2a1f;
 box-shadow:0 18px 44px rgba(11,42,31,.22)}
#stCard .eyebrow{color:#9cc9b6}
#stCard .note,#stCard .note b{color:#a9d4c3}
#stCard .staction{color:#fff;background:rgba(255,255,255,.08);border:1px solid rgba(255,255,255,.12);border-radius:10px;padding:10px 14px;display:inline-block}
#stCard .staction:empty{display:none}
#stCard .stword{font-size:clamp(2.2rem,8vw,3.4rem);font-weight:800;letter-spacing:-.035em;line-height:1.02}
#stCard .stword.good{color:#6ee7b7}#stCard .stword.warn{color:#fdba74}#stCard .stword.bad{color:#fca5a5}#stCard .stword.idle{color:#e6fff4}
#stCard .btn{background:rgba(255,255,255,.08);border-color:rgba(255,255,255,.18);color:#fff}
#stCard .btn:hover{background:rgba(255,255,255,.14);border-color:rgba(255,255,255,.3)}
#stCard .btn.p{background:#d9f5e8;border-color:#d9f5e8;color:#0b2a1f;box-shadow:none}
</style>
</head>
<body>

<div class="ribbon"><b>Device</b><span>On-device console &middot; this Plantae unit only</span></div>

<!-- Warm-up notice. Measured: the first ten minutes after power-up carry
     37-40 % worse scatter with nothing in the reading to show it. The
     numbers stay on screen -- hiding them would teach nobody anything --
     but the page says plainly that they are not yet trustworthy. -->
<!-- Not measuring. The instrument can reject every reading indefinitely --
     probe off, electrode dry, load outside the calibrated span -- and until
     this bar existed the page looked perfectly healthy while nothing was
     recorded. -->
<div class="wrap"><div id="teleBar" class="warmbar teleBar" hidden>
  <b id="teleTitle">Not recording</b>
  <span id="teleMsg">&mdash;</span>
</div></div>

<div class="wrap"><div id="warmBar" class="warmbar" hidden>
  <b>Instrument warming up</b>
  <span>Readings are live but noisier than normal for another <b id="warmLeft">&mdash;</b>. Measured: scatter is 37&ndash;40 % worse in the first ten minutes after power-up. Let it settle before calibrating or recording a result.</span>
  <div class="warmact"><button class="btn" onclick="measureNow()">Measure now</button><span id="warmNow"></span></div>
</div></div>

<header><div class="wrap"><div class="hd">
  <div class="brand"><span class="mk"><svg viewBox='0 0 100 100' xmlns='http://www.w3.org/2000/svg'><defs><linearGradient id='pmkR' x1='12' y1='16' x2='88' y2='90' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='#4CAF50'/><stop offset='.55' stop-color='#22A891'/><stop offset='1' stop-color='#1E9CE0'/></linearGradient><linearGradient id='pmkL' x1='82' y1='17' x2='19' y2='83' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='#7AC143'/><stop offset='.5' stop-color='#3DAE6E'/><stop offset='1' stop-color='#1E9B96'/></linearGradient></defs><circle cx='50' cy='50' r='41' fill='none' stroke='url(#pmkR)' stroke-width='6'/><path d='M82 17C45 20 21 43 19 83C59 80 80 57 82 17Z' fill='url(#pmkL)' stroke='#ffffff' stroke-width='2.6' stroke-linejoin='round'/><path d='M82 17C80 57 59 80 19 83C46 66 68 44 82 17Z' fill='#ffffff' fill-opacity='.16'/><polyline points='25,63 36,63 40,56 44,72 49,37 54,67 58,58 72,58' fill='none' stroke='#ffffff' stroke-width='3.4' stroke-linecap='round' stroke-linejoin='round'/></svg></span><b>Plantae</b><i class="sub">Device</i></div>
  <div class="st"><span class="dot" id="netDot"></span><span id="netTxt">checking&hellip;</span></div>
</div></div></header>

<div class="wrap">
  <nav>
    <button class="on" data-v="pair" onclick="go('pair')">Pairing</button>
    <button data-v="live" onclick="go('live')">Live</button>
    <button data-v="crops" onclick="go('crops')">Crops</button>
    <button data-v="cal" onclick="go('cal')">Calibrate</button>
    <button data-v="wifi" onclick="go('wifi')">Wi-Fi</button>
    <button data-v="sys" onclick="go('sys')">System</button>
  </nav>

  <!-- PAIRING -->
  <section class="view on" id="v-pair">
    <h2>Pair this device</h2>
    <p class="note" style="margin-bottom:14px">
      Copy both codes into your account on the Plantae web dashboard. This device
      generates them itself &mdash; they are unique to this hardware and never change.
    </p>
    <div class="card pair">
      <div class="code">
        <div class="k">Device UUID</div>
        <div class="v" id="uuid">&mdash;</div>
        <div class="a"><button class="btn" onclick="copy('uuid',this)">Copy</button></div>
      </div>
      <div class="code">
        <div class="k">Pairing token</div>
        <div class="v" id="tok">&mdash;</div>
        <div class="a"><button class="btn" onclick="copy('tok',this)" id="tokBtn">Copy</button></div>
      </div>
      <div class="code" id="pinBox" hidden>
        <div class="k">Device PIN</div>
        <div class="v" id="pinV">&mdash;</div>
        <p class="note" style="margin-top:6px">Needed to change settings when this page is opened from your home Wi-Fi, and for wireless firmware updates. This device's own Wi-Fi password is <b id="apPw">&mdash;</b>. Write both down.</p>
      </div>
      <div class="msg warn" id="tokWarn">
        Token hidden. Join the <b>Plantae-Hub</b> Wi-Fi access point and open
        <b>http://192.168.4.1</b> to reveal it. It is only shown on the device's own network.
      </div>
      <div class="row" style="margin-top:12px">
        <div class="f"><button class="btn p" onclick="copyBoth(this)">Copy both codes</button></div>
      </div>
      <p class="note" style="margin-top:8px">One tap copies both. Paste once into the Device UUID box on the web dashboard and it fills in both fields.</p>
      <p class="note">Keep the token private &mdash; anyone holding it can write readings into your account.</p>
    </div>
  </section>

  <!-- LIVE -->
  <section class="view" id="v-live">
    <h2>Live readings</h2>
    <div class="card" id="stCard">
      <div class="eyebrow">How is this plant?</div>
      <div id="stWord" class="stword">&mdash;</div>
      <p id="stDetail" class="note" style="margin-top:6px"></p>
      <p id="stAction" class="staction"></p>
      <div class="row" style="margin-top:12px">
        <div class="f"><button class="btn p" onclick="setHealthy()">This plant is healthy now</button></div>
        <div class="f"><button class="btn" onclick="soilSay('dry')">Soil feels dry</button></div>
        <div class="f"><button class="btn" onclick="soilSay('wet')">Soil feels wet</button></div>
      </div>
      <p id="stFoot" class="note" style="margin-top:8px"></p>
    </div>
    <div class="card" id="pumpCard">
      <div class="eyebrow">Automatic watering</div>
      <p class="note" id="pumpMsg">Checking&hellip;</p>
      <div class="row" style="margin-top:10px">
        <div class="f"><button class="btn p" id="pumpToggle" onclick="pumpToggle()">Turn on</button></div>
        <div class="f"><button class="btn" onclick="pumpTest()">Run once now</button></div>
        <div class="f"><button class="btn" onclick="pumpStop()">Stop</button></div>
      </div>
      <p class="note" style="margin-top:8px">Needs a relay and pump on GPIO 5. Waters only when the plant reads thirsty and the soil is known to be dry.</p>
    </div>
    <div class="card">
      <div class="eyebrow">Ready check</div>
      <table><tbody id="ready"><tr><td colspan="2" style="color:var(--ink3);text-align:center;padding:14px">Checking&hellip;</td></tr></tbody></table>
    </div>
    <div id="nodes"></div>

    <div class="card" id="airCard" style="display:none">
      <div class="eyebrow">Air around the plant</div>
      <table><tbody id="airRows"></tbody></table>
      <p class="note" style="margin-top:8px">From the SHT41 sensor. Shown for context; the reading is corrected with the leaf thermistor, not with this.</p>
    </div>

    <div class="card">
      <div class="eyebrow">Readings over time</div>
      <canvas class="trend" id="trend"></canvas>
      <p class="note" id="trendNote" style="margin-top:8px">Waiting for the first valid reading.</p>
    </div>


    <div class="card">
      <div class="eyebrow">Fleet &amp; rhythm</div>
      <p class="note" style="margin-bottom:12px">
        Every plant here shares one instrument, one afternoon and one power supply.
        When they all move together that is the <b>shared</b> cause &mdash; heat, drift,
        a sagging supply &mdash; and it says nothing about any one plant. The fleet
        figure below is that shared movement, taken as the <b>median</b> so one sick
        plant cannot drag it. Each plant is then shown with the shared part removed:
        what is left belongs to that plant alone.
      </p>
      <div id="fleetHead"></div>
      <table><tbody id="fleetBox"></tbody></table>
      <p class="note" style="margin-top:12px">
        The overnight rhythm needs whole days, not readings. A day counts only when
        the high lands in the afternoon and the low at night &mdash; anything else is
        noise wearing the shape of a rhythm, and is thrown away rather than reported.
      </p>
      <table><tbody id="rhythmBox"></tbody></table>
    </div>

    <div class="card">
      <div class="eyebrow">Record what you see</div>
      <p class="note" style="margin-bottom:12px">
        The device learns what is <b>normal</b> for each plant on its own, but it has
        never been told what any condition actually <b>looks like</b>. Every time you
        can see the truth &mdash; the plant is fine, it is wilting, you found rot &mdash;
        record it here. The reading at that exact moment is saved with your answer.
        After a season these become a real training set.
      </p>
      <div class="row">
        <div class="f"><label>Node</label><select id="obsNode"></select></div>
        <div class="f"><label>What is it?</label>
          <select id="obsLabel">
            <option value="healthy">Healthy</option>
            <option value="water_deficit">Thirsty &mdash; dry soil</option>
            <option value="overwatered">Overwatered</option>
            <option value="root_failure">Root or collar rot</option>
            <option value="membrane_loss">Wilting / tissue dying</option>
            <option value="maceration">Soft rot &mdash; mushy tissue</option>
            <option value="nutrient_deficiency">Nutrient deficiency</option>
            <option value="pest_damage">Pest damage</option>
            <option value="disease_other">Other disease</option>
            <option value="unknown">Not sure</option>
          </select>
        </div>
      </div>
      <div class="row" style="margin-top:10px">
        <div class="f"><label>How bad? (0 none &ndash; 3 severe)</label>
          <select id="obsSev"><option value="">&mdash;</option><option>0</option><option>1</option><option>2</option><option>3</option></select>
        </div>
        <div class="f"><label>Note (optional)</label><input id="obsNote" maxlength="60" placeholder="e.g. lower leaves yellow"></div>
      </div>
      <div class="row" style="margin-top:10px">
        <div class="f" style="justify-content:flex-end"><button class="btn p" onclick="saveObservation()">Record</button></div>
      </div>
      <div class="msg" id="obsMsg"></div>
    </div>

    <div class="card">
      <div class="eyebrow">Tissue layers</div>
      <p class="note" style="margin-bottom:10px">
        Low frequency cannot cross a cell membrane, so the current goes
        <b>around</b> the cells. Higher frequency starts to get <b>through</b> them.
        Comparing the two says how much of the plant the measurement is actually reaching.
      </p>
      <table><tbody id="layers"></tbody></table>
      <div id="layerNote"></div>
    </div>
    <div class="card">
      <div class="eyebrow">Soil &amp; acquisition</div>
      <table><tbody id="acq"></tbody></table>
    </div>
  </section>

  <!-- CROPS -->
  <section class="view" id="v-crops">
    <h2>Crop library</h2>
    <p class="note" style="margin-bottom:14px">
      Assign a crop to each node so readings are scored against thresholds that suit it.
      Stress is measured as <b>percent rise from that plant's own baseline</b>, never as an
      absolute resistance &mdash; absolute impedance depends on electrode placement and stem
      size, so it is not comparable between plants, let alone between species.
    </p>
    <div class="card">
      <div class="f"><label for="cropQ">Search</label><input class="search" id="cropQ" style="margin:0" placeholder="Crop, family, or disease…" oninput="renderCrops()"></div>
      <select id="cropNode" style="display:none"></select>
      <div class="chips" id="cropCats" style="margin-top:12px"></div>
    </div>
    <div id="cropList"></div>
  </section>

  <!-- CALIBRATE -->
  <section class="view" id="v-cal">
    <h2>Calibration</h2>
    <p class="note" style="margin-bottom:14px">
      Connect a known resistor across the same two points the probes use, pick its value,
      then capture. Three points are the minimum for a curve fit, but the fit is only
      <b>trusted</b> once it survives leave-one-out cross-validation &mdash; in practice that
      needs <b>five or six references</b>. Spread them across the decades rather than
      clustering: 1&nbsp;k, 3.3&nbsp;k, 10&nbsp;k, 33&nbsp;k, 100&nbsp;k is an excellent set.
      Values near 10&nbsp;k carry the most information because that is where the divider
      is steepest.
    </p>
    <div class="msg" id="calMsg"></div>
    <div class="card">
      <div class="row">
        <div class="f"><label for="calNode">Node</label><select id="calNode"></select></div>
        <div class="f"><label for="calOhms">Reference</label><select id="calOhms"></select></div>
        <button class="btn p" id="calGo" onclick="capture()">Capture</button>
      </div>
    </div>
    <div class="card">
      <div class="eyebrow">Membrane capacitance &mdash; fixture characterisation</div>
      <p class="note" style="margin:0 0 12px">
        Membrane capacitance is what separates <i>"the sap is more concentrated"</i> from
        <i>"the cell membranes are breaking down"</i> &mdash; both raise impedance, and a
        single-frequency reading cannot tell them apart. To get it, the device sweeps five
        frequencies and fits
        1/|Z|&sup2;&nbsp;=&nbsp;1/R&sup2;&nbsp;+&nbsp;(2&pi;C)&sup2;f&sup2;.
        That needs real ohms, not millivolts &mdash; so the instrument first has to measure
        its own response against <b>known resistors</b>. Capture several, spanning the range
        your plants actually sit in and a little beyond: <b>10&nbsp;k, 22&nbsp;k, 47&nbsp;k,
        100&nbsp;k</b> is a good set. A reading is converted by interpolating between the two
        captured references that bracket it, so accuracy comes from having points nearby &mdash;
        <b>not</b> from one global formula. Measured here: a two-point fit built on 10&nbsp;k
        and 47&nbsp;k reproduced those to 0.4&nbsp;% and then read a 100&nbsp;k resistor
        38&nbsp;% low. Outside the captured span the sweep now returns nothing rather than a
        wrong number.
      </p>
      <div class="row">
        <div class="f"><label for="fxNode">Node</label><select id="fxNode"></select></div>
        <div class="f"><label for="fxOhms">Resistor now connected (&Omega;)</label><input id="fxOhms" type="number" min="1" max="10000000" step="0.1" value="10000"></div>
      </div>
      <div class="row" style="margin-top:10px">
        <div class="f"><button class="btn p" onclick="fixtureCapture()">Capture this resistor</button></div>
        <div class="f"><button class="btn" onclick="sweepNow()">Measure membrane now</button></div>
      </div>
      <div class="row" style="margin-top:10px">
        <div class="f"><button class="btn" onclick="fixtureClear()">Clear all references</button></div>
        <div class="f" style="align-items:center"><span class="note">Each capture takes ~36 s &mdash; five frequencies, five repeats each.</span></div>
      </div>
      <table><tbody id="fxRows"></tbody></table>
      <div class="msg" id="fxMsg"></div>
      <div class="row" style="margin-top:14px">
        <div class="f"><label>Known resistor on the probes (&Omega;)</label><input id="trimOhms" type="number" inputmode="numeric" placeholder="68000"></div>
        <div class="f"><button class="btn p" onclick="trimNow()">Trim to this resistor</button></div>
        <div class="f"><button class="btn" onclick="trimClear()">Remove trim</button></div>
      </div>
      <p class="note" id="trimMsg" style="margin-top:8px">No trim applied.</p>
      <p class="note">Use this when a known resistor reads a little off. Wait for warm-up to finish, clip the resistor on, type its value and press the button (about 10 s). It corrects a small uniform shift; it does not replace calibration.</p>
      <div class="row" style="margin-top:10px">
        <div class="f"><a class="btn" href="/fixture_export" download="plantae-calibration.txt">Back up calibration</a></div>
        <div class="f"><button class="btn" onclick="$('fxFile').click()">Restore from backup</button>
          <input type="file" id="fxFile" accept=".txt,text/plain" style="display:none" onchange="restoreFixture(this)"></div>
      </div>
      <p class="note" style="margin-top:8px">The backup is a small text file holding the references you captured. Restoring replaces the stored calibration, and is refused if the file is damaged or from a different build.</p>
      <p class="note" style="margin-top:10px">
        <b>What the numbers mean.</b> Two independent estimates are made &mdash; one from the
        magnitude fit, one from the phase lag &mdash; and they should agree. Wide disagreement,
        or R&sup2; well below 0.9, means the fit is not describing the sample and the value
        should not be reported.
        <b>Honest limit:</b> 30&ndash;200&nbsp;Hz reaches only the very bottom of the beta
        dispersion; a full Cole&ndash;Cole characterisation needs kHz&ndash;MHz, which the
        ADS1115's 860&nbsp;SPS ceiling puts out of reach. What comes out is a first-order R and C,
        sound for <b>trending one plant against its own history</b> &mdash; not an absolute
        membrane capacitance in F/cm&sup2;. Say it that way at defence and it is defensible.
      </p>
    </div>

    <div class="card">
      <div class="eyebrow">Front-end signal check</div>
      <p class="note" style="margin-bottom:12px">
        Measures the amplifier with the excitation <b>off</b>, then <b>on</b>. If the two are
        the same, the drive is not reaching the amplifier and no calibration can succeed.
        Run this first when the analog board is new or has been changed.
      </p>
      <button class="btn" id="diagGo" onclick="diag()">Run signal check</button>
      <div id="diagOut" style="margin-top:12px"></div>
    </div>

    <div class="card">
      <div class="eyebrow">Stored curve</div>
      <div id="calState"></div>
      <table><tbody id="calRows"></tbody></table>
      <div id="calNote"></div>
      <div class="row" style="margin-top:14px">
        <button class="btn bad" onclick="clearCal()">Clear this node</button>
      </div>
    </div>
  </section>

  <!-- WIFI -->
  <section class="view" id="v-wifi">
    <h2>Network</h2>
    <div class="msg" id="wifiMsg"></div>
    <div class="card">
      <div class="row">
        <div class="f"><label for="ssid">Network</label><input id="ssid" placeholder="SSID" spellcheck="false"></div>
        <div class="f"><label for="pass">Password</label><input id="pass" type="password" placeholder="Leave blank to keep"></div>
        <button class="btn p" onclick="connect()">Connect</button>
      </div>
      <div class="row" style="margin-top:10px">
        <button class="btn" onclick="scan()" id="scanBtn">Scan networks</button>
      </div>
      <div id="scanList"></div>
    </div>
    <div class="card">
      <div class="eyebrow">Cloud</div>
      <div class="row">
        <div class="f"><label for="apikey">Supabase anon key</label><input id="apikey" placeholder="Paste to enable upload" spellcheck="false"></div>
        <button class="btn" onclick="saveKey()">Save</button>
      </div>
      <p class="note" id="keyState" style="margin-top:9px"></p>
    </div>
  </section>

  <!-- SYSTEM -->
  <section class="view" id="v-sys">
    <h2>Manual setup</h2>
    <p class="note" style="margin-bottom:14px">
      These control how the instrument measures. The defaults were chosen by
      experiment &mdash; 30&nbsp;Hz gave twice the repeatability of 100&nbsp;Hz on this
      hardware &mdash; so change them only if you know why.
      <b>Changing the frequency invalidates the calibration curve</b>, because the
      curve belongs to the frequency it was captured at.
    </p>
    <div class="card">
      <div class="eyebrow">Measurement</div>
      <div class="row">
        <div class="f"><label for="cfgSpeed">Measurement speed</label>
          <select id="cfgSpeed" onchange="applySpeed()">
            <option value="100">Fast &mdash; 2.8 readings/s</option>
            <option value="200">Balanced &mdash; 1.9 readings/s</option>
            <option value="333">Precise &mdash; 1.3 readings/s</option>
            <option value="">Custom</option>
          </select></div>
        <div class="f"><label>Excitation (10&ndash;200 Hz)</label><input id="cfgFreq" type="number" min="10" max="200"></div>
      </div>
      <p class="note" id="cfgSpeedHint" style="margin:8px 0 0"></p>
      <div class="row" style="margin-top:10px">
        <div class="f"><label>Live window (ms)</label><input id="cfgWin" type="number" min="50" max="3000" onchange="syncSpeed()"></div>
        <div class="f"><label>Precise window (ms)</label><input id="cfgPrec" type="number" min="100" max="3000"></div>
      </div>
      <div class="row" style="margin-top:10px">
        <div class="f"><label>Readings per node</label><input id="cfgDwell" type="number" min="1" max="20"></div>
        <div class="f"><label for="cfgSnap">Reference lock</label>
          <select id="cfgSnap">
            <option value="1">On &mdash; snap to a calibration point when they agree</option>
            <option value="0">Off &mdash; always report the measurement</option>
          </select></div>
        <div class="f"><label>Sweep every (minutes)</label><input id="cfgSweep" type="number" min="1" max="720"></div>
        <div class="f"><label for="cfgTz">Local time offset (minutes from UTC)</label>
          <input id="cfgTz" type="number" min="-720" max="840" step="15">
          <div class="zs">Philippines is <b>480</b>. Stored timestamps stay UTC &mdash;
          this only decides where the day boundary falls for the overnight
          recovery check. Get it wrong and the day is cut in the middle.</div></div>
      </div>
      <div class="row" style="margin-top:10px">
        <div class="f"><label>Thermistor beta</label><input id="cfgBeta" type="number" min="1000" max="6000"></div>
        <div class="f"><label>Thermistor R25 (&Omega;)</label><input id="cfgR0" type="number" min="100" max="1000000"></div>
      </div>
      <div class="row" style="margin-top:10px">
        <div class="f"><label>Series resistor (&Omega;)</label><input id="cfgSeries" type="number" min="100" max="1000000"></div>
        <div class="f"><label>Temperature coefficient (per &deg;C)</label><input id="cfgTcoef" type="number" step="0.001" min="-0.1" max="0.1"></div>
      </div>
      <div class="row" style="margin-top:10px">
        <div class="f" style="justify-content:flex-end"><button class="btn p" onclick="saveConfig()">Save</button></div>
      </div>
      <table><tbody id="cfgTempRows"></tbody></table>
      <div class="msg" id="cfgMsg"></div>
    </div>

    <div class="card">
      <div class="eyebrow">Drift correction</div>
      <p class="note" style="margin:0 0 12px">
        A fixed 10&nbsp;k&nbsp;&Omega; resistor on this instrument read 9982&nbsp;&Omega;,
        then 9777, then 10100 across three sessions &mdash; about &plusmn;3&nbsp;%, while the
        scatter within one session is 0.55&nbsp;%. The resistor did not move; the shared
        front end did, and it scales every channel by the same factor.
        Wire a known resistor to a spare node, declare it here, and the firmware measures
        that factor and divides it back out of every other channel.
        <b>This is separate from the sap temperature coefficient below</b> &mdash; that one
        corrects the plant, this one corrects the instrument.
      </p>
      <div class="row">
        <div class="f"><label for="cfgRefNode">Reference node</label><select id="cfgRefNode"></select></div>
        <div class="f"><label>Its true resistance (&Omega;)</label><input id="cfgRefOhms" type="number" min="1" max="10000000" step="0.1"></div>
      </div>
      <div class="row" style="margin-top:10px">
        <div class="f"><button class="btn" onclick="saveConfig()">Save reference</button></div>
        <div class="f"><button class="btn p" onclick="learnBaseline()">Set baseline now</button></div>
      </div>
      <table><tbody id="driftRows"></tbody></table>
      <div class="msg" id="driftMsg"></div>
      <p class="note" style="margin-top:10px">
        Press <b>Set baseline now</b> straight after calibrating, with the reference
        resistor connected. That records the gain the calibration belongs to, and every
        later reading is pulled back to it. Do not press it again once the instrument has
        drifted &mdash; that would bake the drift in as if it were correct. The correction
        can only be as stable as the reference resistor, so a 0.1&nbsp;% metal film is
        worth far more here than anywhere else in the build.
      </p>
      <p class="note" style="margin-top:10px">
        <b>Reference lock</b> replaces a reading with a stored calibration value when the
        two agree to within 0.75&nbsp;%. On a known resistor that is what you want &mdash;
        a connected 10&nbsp;k reads exactly 10&nbsp;k. On a <b>plant</b> it is not: the
        snap window is narrower than the measurement noise, so readings drift in and out
        of it at random. Measured here on a 33&nbsp;k reference, <b>17 of 46 readings were
        replaced rather than measured</b>, and that pulled the apparent error from
        &minus;1.63&nbsp;% to &minus;1.02&nbsp;% &mdash; it flatters the numbers while
        quantising away the small slow changes this instrument exists to detect.
        <b>Turn it off when monitoring plants; leave it on when checking against known
        resistors.</b>
      </p>
      <p class="note" style="margin-top:10px">
        Speed sets the live window &mdash; how long each reading integrates. Measured
        on this hardware against a 10&nbsp;k&nbsp;&Omega; reference, two interleaved rounds:
        100&nbsp;ms gave 1.19&nbsp;% scatter, 200&nbsp;ms gave 0.97&nbsp;%, 333&nbsp;ms
        gave 0.55&nbsp;%. Going slower costs a refresh difference you cannot see and
        roughly halves the scatter, so <b>Precise is the right choice for calibration
        and for anything being demonstrated</b>. The precise window is separate and is
        used only for calibration captures and dispersion sweeps.
      </p>
    </div>
    <h2>Storage &amp; sync</h2>
    <div class="card">
      <div class="eyebrow">Offline journal</div>
      <div class="bar"><i id="jBar" style="width:0%"></i></div>
      <table><tbody id="jRows"></tbody></table>
      <p class="note" style="margin-top:10px">
        Readings are written to flash whether or not there is a network. When the device
        comes online the backlog uploads oldest-first, and a record is only marked sent
        after the server confirms it.
      </p>
    </div>
    <div class="card">
      <div class="eyebrow">Device</div>
      <table><tbody id="sysRows"></tbody></table>
      <div class="row" style="margin-top:14px">
        <a class="btn" href="/download_log">Download CSV</a>
        <button class="btn bad" onclick="wipeLog()">Clear log</button>
      </div>
    </div>
  </section>
</div>

<div class="toast" id="toast"></div>

<script>
var CROPS = [
/* ---- Solanaceae ---- */
{id:'tomato',e:'🍅',n:'Tomato',s:'Solanum lycopersicum',f:'Solanaceae',c:'fruiting',ph:1,d:'moderate',
 w:'Even moisture. Swings cause blossom-end rot and fruit cracking.',
 dis:[
  {n:'Bacterial wilt',p:'Ralstonia solanacearum',sy:'Sudden wilt of a healthy-looking plant, no yellowing. Cut stem oozes milky strands in water.',fa:'Warm wet soil above 24 °C, poor drainage, replanting solanaceae.',tel:'Sharp impedance rise while soil stays wet — the vascular bundle is blocked.'},
  {n:'Fusarium wilt',p:'Fusarium oxysporum f.sp. lycopersici',sy:'Yellowing on one side of the plant or one side of a leaf, progressing upward. Brown vascular ring inside the stem.',fa:'Warm acidic soil, monoculture.',tel:'Slow one-sided rise over days with soil moisture normal.'},
  {n:'Early blight',p:'Alternaria solani',sy:'Dark spots with concentric rings and a yellow halo on lower leaves, moving upward.',fa:'Warm humid, prolonged leaf wetness.',tel:'Gradual rise as leaf area is lost; soil normal.'},
  {n:'Late blight',p:'Phytophthora infestans',sy:'Greasy grey-green patches on leaves, white mould underneath in humidity, rapid collapse.',fa:'Cool wet nights, high humidity.',tel:'Rapid rise once stems are girdled; often too fast to catch early.'}]},

{id:'eggplant',e:'🍆',n:'Eggplant',s:'Solanum melongena',f:'Solanaceae',c:'fruiting',ph:1,d:'moderate',
 w:'Deep, regular watering. Drought hardens fruit and turns it bitter.',
 dis:[
  {n:'Bacterial wilt',p:'Ralstonia solanacearum',sy:'Rapid wilt with leaves still green; brown vascular tissue.',fa:'Hot wet soil, waterlogging.',tel:'Impedance rise with wet soil — classic decoupling.'},
  {n:'Phomopsis blight',p:'Phomopsis vexans',sy:'Sunken grey lesions on fruit, leaf spots, stem cankers.',fa:'Warm humid weather, infected seed.',tel:'Moderate rise as canopy declines.'},
  {n:'Fruit and shoot borer',p:'Leucinodes orbonalis (insect)',sy:'Wilted shoot tips, bore holes in fruit with frass.',fa:'Year-round in the tropics.',tel:'Little impedance change — this is a visual scouting job.'}]},

{id:'chili',e:'🌶️',n:'Chili / Pepper',s:'Capsicum annuum',f:'Solanaceae',c:'fruiting',ph:1,d:'moderate',
 w:'Moderate, consistent. Waterlogging kills roots quickly.',
 dis:[
  {n:'Anthracnose',p:'Colletotrichum spp.',sy:'Sunken dark circular lesions on ripening fruit with pink spore masses.',fa:'Warm wet weather at fruiting.',tel:'Minimal stem effect; fruit-stage disease.'},
  {n:'Phytophthora blight',p:'Phytophthora capsici',sy:'Dark stem lesion at soil line, sudden permanent wilt.',fa:'Saturated soil, heavy rain.',tel:'Steep rise with saturated soil — root and collar destroyed.'},
  {n:'Bacterial wilt',p:'Ralstonia solanacearum',sy:'Green wilt, vascular browning.',fa:'Hot wet soil.',tel:'Rise despite wet soil.'}]},

{id:'potato',e:'🥔',n:'Potato',s:'Solanum tuberosum',f:'Solanaceae',c:'root',ph:0,d:'high',
 w:'Consistent moisture during tuber bulking; irregular water causes knobbly tubers.',
 dis:[
  {n:'Late blight',p:'Phytophthora infestans',sy:'Water-soaked leaf lesions, white sporulation, foul-smelling tuber rot.',fa:'Cool humid, 10–20 °C with wet foliage.',tel:'Rapid rise during collapse.'},
  {n:'Bacterial wilt / brown rot',p:'Ralstonia solanacearum',sy:'Wilt, vascular browning, bacterial ooze from tuber eyes.',fa:'Warm wet soil.',tel:'Rise with wet soil.'},
  {n:'Black scurf',p:'Rhizoctonia solani',sy:'Black crust on tubers, stem cankers, delayed emergence.',fa:'Cool wet planting conditions.',tel:'Elevated baseline from stunted vasculature.'}]},

/* ---- Grains ---- */
{id:'rice',e:'🌾',n:'Rice',s:'Oryza sativa',f:'Poaceae',c:'grain',ph:1,d:'high',
 w:'Flooded or saturated through tillering; drainage before harvest.',
 dis:[
  {n:'Rice blast',p:'Magnaporthe oryzae',sy:'Diamond-shaped lesions with grey centres; neck blast whitens the panicle.',fa:'High humidity, heavy nitrogen, big day–night temperature swing.',tel:'Rising stem impedance as neck tissue dies, even in flooded paddy.'},
  {n:'Bacterial leaf blight',p:'Xanthomonas oryzae pv. oryzae',sy:'Yellow wavy margins from leaf tips drying downward; kresek wilt in seedlings.',fa:'Typhoon damage, flooding, high nitrogen.',tel:'Rise with saturated soil — water is available but not moving.'},
  {n:'Sheath blight',p:'Rhizoctonia solani',sy:'Oval greenish-grey lesions on sheaths near the waterline.',fa:'Dense planting, high humidity.',tel:'Moderate rise with lodging.'},
  {n:'Tungro',p:'Rice tungro virus (green leafhopper)',sy:'Orange-yellow discolouration, stunting, few tillers.',fa:'Leafhopper pressure.',tel:'Elevated baseline; stunted plants read differently from the start.'}]},

{id:'corn',e:'🌽',n:'Corn / Maize',s:'Zea mays',f:'Poaceae',c:'grain',ph:1,d:'moderate',
 w:'Critical at tasselling and silking — drought here costs yield irreversibly.',
 dis:[
  {n:'Downy mildew',p:'Peronosclerospora philippinensis',sy:'Chlorotic streaks parallel to veins, white downy growth underneath, stunting.',fa:'Warm humid, heavy dew, young plants.',tel:'Elevated baseline in stunted plants.'},
  {n:'Common rust',p:'Puccinia sorghi',sy:'Cinnamon-brown pustules on both leaf surfaces.',fa:'Cool humid.',tel:'Gradual rise as leaf area falls.'},
  {n:'Stalk rot',p:'Fusarium / Diplodia spp.',sy:'Soft shredded pith, lodging, premature death.',fa:'Drought then heavy rain, high plant density.',tel:'Erratic then sharp rise as stalk tissue disintegrates.'}]},

/* ---- Fruit and plantation ---- */
{id:'banana',e:'🍌',n:'Banana',s:'Musa acuminata',f:'Musaceae',c:'tree',ph:1,d:'high',
 w:'Heavy and frequent — very large leaf area, shallow roots.',
 dis:[
  {n:'Panama disease (TR4)',p:'Fusarium oxysporum f.sp. cubense',sy:'Older leaves yellow and collapse into a skirt; pseudostem splits; reddish-brown vascular strands.',fa:'Soil-borne, persists for decades; spread on tools and soil.',tel:'Sustained rise over weeks with adequate soil moisture — the definitive decoupling case.'},
  {n:'Moko / bacterial wilt',p:'Ralstonia solanacearum race 2',sy:'Rapid yellowing and wilt, blackened vascular tissue, bacterial ooze.',fa:'Insect spread at flowering, contaminated tools.',tel:'Fast rise with wet soil.'},
  {n:'Black Sigatoka',p:'Pseudocercospora fijiensis',sy:'Dark streaks becoming necrotic blotches, premature ripening.',fa:'Warm humid, dense stands.',tel:'Slow rise tracking leaf-area loss.'}]},

{id:'mango',e:'🥭',n:'Mango',s:'Mangifera indica',f:'Anacardiaceae',c:'tree',ph:1,d:'low',
 w:'Deep-rooted, drought-tolerant when mature. Withhold water before flowering.',
 dis:[
  {n:'Anthracnose',p:'Colletotrichum gloeosporioides',sy:'Black spots on flowers and fruit, blossom blight, post-harvest rot.',fa:'Rain during flowering, high humidity.',tel:'Little stem effect — flower and fruit disease.'},
  {n:'Powdery mildew',p:'Oidium mangiferae',sy:'White powder on panicles and young leaves, flower drop.',fa:'Cool dry nights with humid mornings.',tel:'Minimal.'},
  {n:'Bacterial black spot',p:'Xanthomonas campestris pv. mangiferaeindicae',sy:'Angular water-soaked leaf lesions, raised fruit cankers.',fa:'Wind-driven rain.',tel:'Minimal.'}]},

{id:'coconut',e:'🥥',n:'Coconut',s:'Cocos nucifera',f:'Arecaceae',c:'tree',ph:1,d:'low',
 w:'Tolerates drought once established; young palms need regular water.',
 dis:[
  {n:'Cadang-cadang',p:'Coconut cadang-cadang viroid',sy:'Yellow leaf spots, progressive frond reduction, fatal over years.',fa:'Endemic to parts of the Philippines.',tel:'Very slow baseline rise over months.'},
  {n:'Bud rot',p:'Phytophthora palmivora',sy:'Spear leaf yellows and pulls out easily with foul smell; crown collapses.',fa:'Prolonged wet weather.',tel:'Sharp rise once the growing point dies.'}]},

{id:'coffee',e:'☕',n:'Coffee',s:'Coffea arabica',f:'Rubiaceae',c:'tree',ph:1,d:'moderate',
 w:'Even moisture; needs a dry spell to trigger flowering.',
 dis:[
  {n:'Coffee leaf rust',p:'Hemileia vastatrix',sy:'Yellow-orange powdery spots on leaf undersides, heavy defoliation.',fa:'Warm humid, 21–25 °C.',tel:'Progressive rise as the canopy thins.'},
  {n:'Coffee berry borer',p:'Hypothenemus hampei (insect)',sy:'Small holes at the berry tip.',fa:'Year-round.',tel:'None — scouting task.'}]},

{id:'cacao',e:'🍫',n:'Cacao',s:'Theobroma cacao',f:'Malvaceae',c:'tree',ph:1,d:'high',
 w:'Consistently moist, shaded, never waterlogged.',
 dis:[
  {n:'Black pod',p:'Phytophthora palmivora',sy:'Dark spreading lesions on pods, internal bean rot.',fa:'High rainfall, poor airflow.',tel:'Minimal stem effect.'},
  {n:'Vascular streak dieback',p:'Ceratobasidium theobromae',sy:'Yellowing leaves with green spots, dieback from branch tips, brown vascular streaks.',fa:'Wet season, spore spread by wind.',tel:'Rising impedance with adequate soil water — vascular blockage.'}]},

{id:'papaya',e:'🫐',n:'Papaya',s:'Carica papaya',f:'Caricaceae',c:'tree',ph:1,d:'high',
 w:'Frequent water but sharp drainage; extremely intolerant of standing water.',
 dis:[
  {n:'Papaya ringspot virus',p:'PRSV (aphid-borne)',sy:'Mosaic mottling, oily streaks on the petiole and trunk, ringed fruit.',fa:'Aphid vectors, nearby infected plants.',tel:'Gradual baseline rise, stunting.'},
  {n:'Phytophthora root and collar rot',p:'Phytophthora palmivora',sy:'Water-soaked collar lesion, sudden topple.',fa:'Waterlogged soil.',tel:'Rise with saturated soil — the clearest root-failure signature.'}]},

{id:'calamansi',e:'🍊',n:'Calamansi / Citrus',s:'Citrofortunella microcarpa',f:'Rutaceae',c:'tree',ph:1,d:'moderate',
 w:'Regular deep watering; dislikes both drought and waterlogging.',
 dis:[
  {n:'Huanglongbing (greening)',p:'Candidatus Liberibacter asiaticus',sy:'Asymmetric blotchy leaf mottle, yellow shoots, small lopsided bitter fruit. Incurable.',fa:'Asian citrus psyllid.',tel:'Slow multi-month baseline rise as phloem is destroyed.'},
  {n:'Citrus canker',p:'Xanthomonas citri',sy:'Raised corky lesions with oily margins on leaves, twigs and fruit.',fa:'Wind-driven rain, leaf miner wounds.',tel:'Minimal.'}]},

{id:'pineapple',e:'🍍',n:'Pineapple',s:'Ananas comosus',f:'Bromeliaceae',c:'fruiting',ph:1,d:'low',
 w:'Very drought-tolerant (CAM). Overwatering causes rot.',
 dis:[
  {n:'Heart rot',p:'Phytophthora nicotianae',sy:'Central leaves pull out easily, rotten base, foul smell.',fa:'Waterlogged soil, heavy rain.',tel:'Rise with wet soil.'},
  {n:'Mealybug wilt',p:'Pineapple mealybug wilt virus',sy:'Leaf tips redden and curl, roots collapse.',fa:'Mealybugs tended by ants.',tel:'Progressive rise as roots fail.'}]},

{id:'avocado',e:'🥑',n:'Avocado',s:'Persea americana',f:'Lauraceae',c:'tree',ph:0,d:'high',
 w:'Deep infrequent watering with excellent drainage. Roots are very oxygen-hungry.',
 dis:[
  {n:'Phytophthora root rot',p:'Phytophthora cinnamomi',sy:'Small pale wilting leaves, dieback, blackened brittle feeder roots.',fa:'Heavy or poorly drained soil.',tel:'Textbook case: impedance climbs while soil reads wet.'},
  {n:'Anthracnose',p:'Colletotrichum gloeosporioides',sy:'Dark sunken fruit lesions, usually post-harvest.',fa:'Wet weather near maturity.',tel:'Minimal.'}]},

/* ---- Cucurbits ---- */
{id:'ampalaya',e:'🥒',n:'Ampalaya / Bitter gourd',s:'Momordica charantia',f:'Cucurbitaceae',c:'vine',ph:1,d:'moderate',
 w:'Steady moisture through flowering and fruiting.',
 dis:[
  {n:'Downy mildew',p:'Pseudoperonospora cubensis',sy:'Angular yellow patches bounded by veins, purple-grey growth underneath.',fa:'Cool humid nights, leaf wetness.',tel:'Gradual rise as leaves die.'},
  {n:'Fusarium wilt',p:'Fusarium oxysporum',sy:'One-sided wilt, vascular browning at the base.',fa:'Warm soil, monoculture.',tel:'Rise with soil moisture adequate.'}]},

{id:'cucumber',e:'🥒',n:'Cucumber',s:'Cucumis sativus',f:'Cucurbitaceae',c:'vine',ph:1,d:'high',
 w:'Shallow-rooted and very thirsty; water stress makes fruit bitter.',
 dis:[
  {n:'Downy mildew',p:'Pseudoperonospora cubensis',sy:'Angular vein-bounded yellow lesions, rapid defoliation.',fa:'Humid nights.',tel:'Rise tracking leaf loss.'},
  {n:'Powdery mildew',p:'Podosphaera xanthii',sy:'White powder on upper leaf surfaces.',fa:'Warm dry days, humid nights.',tel:'Moderate rise.'},
  {n:'Fusarium wilt',p:'Fusarium oxysporum f.sp. cucumerinum',sy:'Wilt with vascular discolouration.',fa:'Warm soil.',tel:'Rise with wet soil.'}]},

{id:'squash',e:'🎃',n:'Squash / Kalabasa',s:'Cucurbita maxima',f:'Cucurbitaceae',c:'vine',ph:1,d:'moderate',
 w:'Deep watering; large leaves wilt visibly at midday even when well watered.',
 dis:[
  {n:'Powdery mildew',p:'Podosphaera xanthii',sy:'White powdery patches, premature leaf death.',fa:'Warm days, humid nights.',tel:'Gradual rise.'},
  {n:'Downy mildew',p:'Pseudoperonospora cubensis',sy:'Angular chlorotic lesions.',fa:'Wet humid.',tel:'Gradual rise.'}]},

{id:'watermelon',e:'🍉',n:'Watermelon',s:'Citrullus lanatus',f:'Cucurbitaceae',c:'vine',ph:1,d:'moderate',
 w:'Heavy during vine growth, reduce at ripening to concentrate sugars.',
 dis:[
  {n:'Fusarium wilt',p:'Fusarium oxysporum f.sp. niveum',sy:'Runner wilts one at a time, vascular browning.',fa:'Warm soil, short rotations.',tel:'Rise with soil moisture normal.'},
  {n:'Anthracnose',p:'Colletotrichum orbiculare',sy:'Dark leaf spots, sunken fruit lesions.',fa:'Warm wet.',tel:'Moderate rise.'}]},

/* ---- Leafy greens and brassicas ---- */
{id:'pechay',e:'🥬',n:'Pechay / Bok choy',s:'Brassica rapa chinensis',f:'Brassicaceae',c:'leafy',ph:1,d:'high',
 w:'Constant moisture. Any check in growth causes bolting and bitterness.',
 dis:[
  {n:'Black rot',p:'Xanthomonas campestris pv. campestris',sy:'V-shaped yellow lesions from leaf margins with blackened veins.',fa:'Warm wet, splashing, infected seed.',tel:'Rise as vascular tissue blackens, soil normal.'},
  {n:'Clubroot',p:'Plasmodiophora brassicae',sy:'Swollen distorted roots, midday wilt that recovers overnight.',fa:'Acidic waterlogged soil.',tel:'Rise with wet soil, plus loss of overnight recovery.'},
  {n:'Downy mildew',p:'Hyaloperonospora brassicae',sy:'Yellow patches with white growth underneath.',fa:'Cool humid.',tel:'Gradual rise.'}]},

{id:'cabbage',e:'🥬',n:'Cabbage',s:'Brassica oleracea var. capitata',f:'Brassicaceae',c:'leafy',ph:1,d:'moderate',
 w:'Even moisture; irregular water splits heads.',
 dis:[
  {n:'Black rot',p:'Xanthomonas campestris',sy:'V-shaped marginal lesions, black veins, foul smell.',fa:'Warm wet.',tel:'Rise despite adequate soil water.'},
  {n:'Clubroot',p:'Plasmodiophora brassicae',sy:'Galled roots, stunting, wilting in heat.',fa:'Acidic wet soil.',tel:'Wet soil with rising impedance.'}]},

{id:'lettuce',e:'🥬',n:'Lettuce',s:'Lactuca sativa',f:'Asteraceae',c:'leafy',ph:0,d:'high',
 w:'Shallow roots, needs frequent light watering. Heat causes bolting.',
 dis:[
  {n:'Downy mildew',p:'Bremia lactucae',sy:'Pale angular patches with white growth underneath.',fa:'Cool humid, dew.',tel:'Gradual rise.'},
  {n:'Bottom rot',p:'Rhizoctonia solani',sy:'Rusty sunken lesions on lower leaves touching soil.',fa:'Wet soil contact.',tel:'Rise with wet soil.'}]},

{id:'kangkong',e:'🌿',n:'Kangkong / Water spinach',s:'Ipomoea aquatica',f:'Convolvulaceae',c:'leafy',ph:1,d:'high',
 w:'Semi-aquatic; keep saturated or standing.',
 dis:[
  {n:'White rust',p:'Albugo ipomoeae-aquaticae',sy:'White blister-like pustules on leaf undersides.',fa:'High humidity.',tel:'Minor rise.'},
  {n:'Leaf spot',p:'Cercospora spp.',sy:'Brown spots with pale centres.',fa:'Warm wet, dense stands.',tel:'Minor rise.'}]},

{id:'mustasa',e:'🥬',n:'Mustard greens',s:'Brassica juncea',f:'Brassicaceae',c:'leafy',ph:1,d:'high',
 w:'Steady moisture for tender leaves.',
 dis:[
  {n:'Downy mildew',p:'Hyaloperonospora parasitica',sy:'Yellow blotches with grey growth beneath.',fa:'Cool humid nights.',tel:'Gradual rise.'},
  {n:'Alternaria leaf spot',p:'Alternaria brassicae',sy:'Dark target-like spots.',fa:'Warm wet.',tel:'Gradual rise.'}]},

/* ---- Alliums ---- */
{id:'onion',e:'🧅',n:'Onion',s:'Allium cepa',f:'Amaryllidaceae',c:'bulb',ph:1,d:'moderate',
 w:'Regular water during bulking, then dry off before harvest.',
 dis:[
  {n:'Purple blotch',p:'Alternaria porri',sy:'Small white flecks becoming purple zonate lesions; leaves collapse.',fa:'Warm humid, dew.',tel:'Gradual rise as foliage dies.'},
  {n:'Basal rot',p:'Fusarium oxysporum f.sp. cepae',sy:'Yellowing tips, rotted basal plate, roots pink and decayed.',fa:'Warm soil.',tel:'Rise with wet soil.'}]},

{id:'garlic',e:'🧄',n:'Garlic',s:'Allium sativum',f:'Amaryllidaceae',c:'bulb',ph:1,d:'moderate',
 w:'Moderate; stop watering as tops fall to cure the bulbs.',
 dis:[
  {n:'Purple blotch',p:'Alternaria porri',sy:'Zonate purple lesions on leaves.',fa:'Humid warm.',tel:'Gradual rise.'},
  {n:'White rot',p:'Stromatinia cepivora',sy:'Yellow wilting, fluffy white mycelium and black sclerotia at the base.',fa:'Cool moist soil; persists for years.',tel:'Rise with adequate soil water.'}]},

/* ---- Legumes ---- */
{id:'sitao',e:'🫘',n:'Sitao / Yardlong bean',s:'Vigna unguiculata ssp. sesquipedalis',f:'Fabaceae',c:'legume',ph:1,d:'moderate',
 w:'Moderate; heat- and drought-hardy once established.',
 dis:[
  {n:'Rust',p:'Uromyces vignae',sy:'Reddish-brown pustules on leaf undersides.',fa:'Warm humid.',tel:'Gradual rise with defoliation.'},
  {n:'Anthracnose',p:'Colletotrichum lindemuthianum',sy:'Dark sunken lesions on pods and stems.',fa:'Cool wet.',tel:'Moderate rise.'}]},

{id:'mungbean',e:'🫛',n:'Mungbean / Munggo',s:'Vigna radiata',f:'Fabaceae',c:'legume',ph:1,d:'low',
 w:'Drought-tolerant; dislikes waterlogging.',
 dis:[
  {n:'Cercospora leaf spot',p:'Cercospora canescens',sy:'Circular spots with grey centres and reddish margins.',fa:'Humid warm.',tel:'Gradual rise.'},
  {n:'Powdery mildew',p:'Erysiphe polygoni',sy:'White powder on leaves, early senescence.',fa:'Dry days, humid nights.',tel:'Moderate rise.'}]},

{id:'peanut',e:'🥜',n:'Peanut',s:'Arachis hypogaea',f:'Fabaceae',c:'legume',ph:1,d:'low',
 w:'Moderate; critical at pegging and pod fill.',
 dis:[
  {n:'Leaf spot',p:'Cercospora arachidicola',sy:'Dark spots with yellow halos, heavy defoliation.',fa:'Warm humid.',tel:'Gradual rise.'},
  {n:'Rust',p:'Puccinia arachidis',sy:'Orange pustules on leaf undersides.',fa:'Warm humid.',tel:'Gradual rise.'}]},

{id:'soybean',e:'🫘',n:'Soybean',s:'Glycine max',f:'Fabaceae',c:'legume',ph:0,d:'moderate',
 w:'Critical at pod fill.',
 dis:[
  {n:'Soybean rust',p:'Phakopsora pachyrhizi',sy:'Tan lesions with raised pustules underneath, rapid defoliation.',fa:'Warm humid, extended leaf wetness.',tel:'Rise as canopy collapses.'},
  {n:'Bacterial pustule',p:'Xanthomonas axonopodis pv. glycines',sy:'Small raised pustules with yellow halos.',fa:'Warm wet.',tel:'Minor rise.'}]},

/* ---- Roots and tubers ---- */
{id:'camote',e:'🍠',n:'Camote / Sweet potato',s:'Ipomoea batatas',f:'Convolvulaceae',c:'root',ph:1,d:'low',
 w:'Drought-tolerant. Excess water gives leaves at the expense of roots.',
 dis:[
  {n:'Scab',p:'Elsinoë batatas',sy:'Corky lesions on vines and leaf veins, curled distorted leaves.',fa:'Wet windy weather.',tel:'Minor rise.'},
  {n:'Fusarium wilt',p:'Fusarium oxysporum f.sp. batatas',sy:'Yellowing, wilting, vascular browning in the stem.',fa:'Warm soil.',tel:'Rise with adequate soil moisture.'}]},

{id:'cassava',e:'🍠',n:'Cassava / Kamoteng kahoy',s:'Manihot esculenta',f:'Euphorbiaceae',c:'root',ph:1,d:'low',
 w:'Very drought-hardy. Waterlogging rots the roots.',
 dis:[
  {n:'Cassava mosaic',p:'Cassava mosaic geminivirus (whitefly)',sy:'Yellow mosaic, distorted reduced leaflets, stunting.',fa:'Whitefly pressure, infected cuttings.',tel:'Elevated baseline, stunted growth.'},
  {n:'Bacterial blight',p:'Xanthomonas axonopodis pv. manihotis',sy:'Angular water-soaked spots, wilting, gum exudate, dieback.',fa:'Wet season.',tel:'Rise with wet soil.'}]},

{id:'gabi',e:'🥔',n:'Gabi / Taro',s:'Colocasia esculenta',f:'Araceae',c:'root',ph:1,d:'high',
 w:'Wants constantly wet, even flooded, soil.',
 dis:[
  {n:'Taro leaf blight',p:'Phytophthora colocasiae',sy:'Water-soaked spots with yellow ooze that enlarge and destroy the leaf.',fa:'High rainfall, humidity.',tel:'Rise despite saturated soil.'}]},

{id:'ginger',e:'🫚',n:'Ginger / Luya',s:'Zingiber officinale',f:'Zingiberaceae',c:'root',ph:1,d:'moderate',
 w:'Consistently moist, never waterlogged; needs sharp drainage.',
 dis:[
  {n:'Bacterial wilt',p:'Ralstonia solanacearum',sy:'Lower leaves yellow and curl, pseudostem base watery, milky ooze from cut rhizome.',fa:'Warm wet soil.',tel:'Rise with wet soil — decoupling.'},
  {n:'Rhizome rot',p:'Pythium spp.',sy:'Soft watery rhizome rot, foul smell, yellowing shoots.',fa:'Waterlogging.',tel:'Rise with saturated soil.'}]},

{id:'carrot',e:'🥕',n:'Carrot',s:'Daucus carota',f:'Apiaceae',c:'root',ph:0,d:'moderate',
 w:'Even moisture. Drought then rain splits roots.',
 dis:[
  {n:'Alternaria leaf blight',p:'Alternaria dauci',sy:'Dark brown leaf margins, tops collapse.',fa:'Warm humid.',tel:'Gradual rise.'},
  {n:'Cavity spot',p:'Pythium spp.',sy:'Sunken elliptical lesions across the root.',fa:'Wet heavy soil.',tel:'Rise with wet soil.'}]},

{id:'radish',e:'🥗',n:'Radish / Labanos',s:'Raphanus sativus',f:'Brassicaceae',c:'root',ph:1,d:'high',
 w:'Fast, even moisture. Stress makes roots pithy and hot.',
 dis:[
  {n:'Clubroot',p:'Plasmodiophora brassicae',sy:'Galled roots, wilting in heat.',fa:'Acidic wet soil.',tel:'Wet soil with rising impedance.'},
  {n:'Downy mildew',p:'Hyaloperonospora parasitica',sy:'Yellow leaf patches, grey underside growth.',fa:'Cool humid.',tel:'Gradual rise.'}]},

/* ---- Other vegetables ---- */
{id:'okra',e:'🌱',n:'Okra',s:'Abelmoschus esculentus',f:'Malvaceae',c:'fruiting',ph:1,d:'low',
 w:'Heat- and drought-tolerant; steady water improves pod tenderness.',
 dis:[
  {n:'Fusarium wilt',p:'Fusarium oxysporum',sy:'Yellowing, wilting, vascular browning.',fa:'Warm soil.',tel:'Rise with soil moisture normal.'},
  {n:'Cercospora leaf spot',p:'Cercospora abelmoschi',sy:'Sooty grey mould patches on leaf undersides, defoliation.',fa:'Humid warm.',tel:'Gradual rise.'}]},

/* ---- Herbs ---- */
{id:'basil',e:'🌿',n:'Sweet Basil',s:'Ocimum basilicum',f:'Lamiaceae',c:'herb',ph:1,d:'high',
 w:'Frequent light watering; wilts fast and recovers fast.',
 dis:[
  {n:'Basil downy mildew',p:'Peronospora belbahrii',sy:'Yellowing between veins with grey fuzz on the underside.',fa:'Humid warm nights.',tel:'Rise as leaves are lost.'},
  {n:'Fusarium wilt',p:'Fusarium oxysporum f.sp. basilici',sy:'Sudden one-sided wilt, brown streaks in the stem.',fa:'Infected seed, warm soil.',tel:'Rise with adequate soil water.'}]},

{id:'mint',e:'🌿',n:'Mint',s:'Mentha spp.',f:'Lamiaceae',c:'herb',ph:0,d:'high',
 w:'Keep consistently moist; tolerates more water than most herbs.',
 dis:[
  {n:'Mint rust',p:'Puccinia menthae',sy:'Orange pustules on leaf undersides, distorted shoots.',fa:'Humid.',tel:'Gradual rise.'},
  {n:'Verticillium wilt',p:'Verticillium dahliae',sy:'Stunting, one-sided yellowing, vascular discolouration.',fa:'Cool soil, infected stock.',tel:'Rise with soil moisture normal.'}]},

{id:'lemongrass',e:'🌾',n:'Lemongrass / Tanglad',s:'Cymbopogon citratus',f:'Poaceae',c:'herb',ph:1,d:'low',
 w:'Drought-hardy once clumped; water during establishment.',
 dis:[
  {n:'Leaf blight',p:'Curvularia / Colletotrichum spp.',sy:'Reddish-brown streaks and tip dieback.',fa:'Warm wet, crowded clumps.',tel:'Minor rise.'}]},

/* ---- Ornamental and indoor ---- */
{id:'snake',e:'🪴',n:'Snake Plant',s:'Sansevieria trifasciata',f:'Asparagaceae',c:'succulent',ph:1,d:'low',
 w:'Very infrequent. Let the medium dry completely; overwatering is the main killer.',
 dis:[
  {n:'Root rot',p:'Pythium / Fusarium spp.',sy:'Soft mushy leaf bases, foul smell, leaves fall at the crown.',fa:'Overwatering, dense mix, no drainage.',tel:'Rise with WET soil — the diagnostic pattern for this plant.'},
  {n:'Southern blight',p:'Sclerotium rolfsii',sy:'White mycelial fan at the base with mustard-seed sclerotia.',fa:'Warm wet medium.',tel:'Rise with wet soil.'}]},

{id:'aloe',e:'🌵',n:'Aloe Vera',s:'Aloe barbadensis',f:'Asphodelaceae',c:'succulent',ph:1,d:'low',
 w:'Deep but rare watering; must dry between.',
 dis:[
  {n:'Root and basal rot',p:'Pythium / Phytophthora spp.',sy:'Base turns brown and soft, leaves collapse outward.',fa:'Overwatering, cold wet medium.',tel:'Rise with wet soil.'},
  {n:'Aloe rust',p:'Uromyces aloes',sy:'Black-brown circular spots on leaves.',fa:'Cool humid.',tel:'Minimal.'}]},

{id:'orchid',e:'🪷',n:'Orchid',s:'Dendrobium / Phalaenopsis spp.',f:'Orchidaceae',c:'ornamental',ph:1,d:'moderate',
 w:'Epiphytic — water the medium then let it dry; never leave roots standing.',
 dis:[
  {n:'Bacterial soft rot',p:'Dickeya / Pectobacterium spp.',sy:'Water-soaked translucent patches spreading fast, foul smell.',fa:'Water sitting in the crown, poor airflow.',tel:'Rapid rise as tissue liquefies.'},
  {n:'Black rot',p:'Phytophthora cactorum',sy:'Purple-black rot spreading from the base upward.',fa:'Overwatering, splashing.',tel:'Rise with wet medium.'}]},

{id:'pothos',e:'🍃',n:'Pothos',s:'Epipremnum aureum',f:'Araceae',c:'ornamental',ph:1,d:'moderate',
 w:'Let the top few centimetres dry; very forgiving of underwatering.',
 dis:[
  {n:'Root rot',p:'Pythium spp.',sy:'Yellowing leaves, black mushy roots.',fa:'Overwatering, no drainage.',tel:'Rise with wet soil.'},
  {n:'Bacterial leaf spot',p:'Pseudomonas cichorii',sy:'Water-soaked spots with yellow halos.',fa:'Wet foliage, poor airflow.',tel:'Minimal.'}]}
];
var STRESS = { high:{mild:6,severe:14}, moderate:{mild:8,severe:18}, low:{mild:12,severe:25} };
var CATS = {fruiting:'Fruiting',leafy:'Leafy',root:'Root & tuber',legume:'Legume',grain:'Grain',
            tree:'Tree & plantation',vine:'Vine & cucurbit',bulb:'Bulb',herb:'Herb',
            succulent:'Succulent',ornamental:'Ornamental'};

var OHMS=[100,220,330,470,680,1000,1500,2200,3300,4700,6800,10000,15000,22000,33000,47000,68000,100000,150000,220000,330000,470000,680000,1000000];
var cropFilter='all';
var nodeCount=2, calNode=0;
function $(i){return document.getElementById(i)}
function toast(m){var t=$('toast');t.textContent=m;t.classList.add('on');clearTimeout(t._t);t._t=setTimeout(function(){t.classList.remove('on')},2800)}
function msg(id,txt,kind){var e=$(id);e.textContent=txt;e.className='msg on '+(kind||'');}
function hide(id){$(id).className='msg'}
function ohm(v){if(v==null)return '—';var n=+v;if(!isFinite(n)||n<=0)return '—';
 if(n>=1e6)return (n/1e6).toFixed(3)+' MΩ';if(n>=1e3)return (n/1e3).toFixed(3)+' kΩ';return n.toFixed(1)+' Ω'}
function go(v){
 var s=document.querySelectorAll('.view');for(var i=0;i<s.length;i++)s[i].classList.remove('on');
 $('v-'+v).classList.add('on');
 var b=document.querySelectorAll('nav button');for(var j=0;j<b.length;j++)b[j].classList.toggle('on',b[j].dataset.v===v);
 if(v==='cal'){loadCal();loadFixture();} if(v==='sys')loadSys(); if(v==='wifi')loadSettings(); if(v==='crops')renderCrops();
 if(v==='live'){setTimeout(drawTrend,60);loadTrendLog();}
}
function copy(id,btn){
 var t=$(id).textContent.trim();
 if(t.indexOf('…')>=0){toast('Token is hidden on this network.');return}
 function done(){var o=btn.textContent;btn.textContent='Copied';setTimeout(function(){btn.textContent=o},1400)}
 if(navigator.clipboard&&navigator.clipboard.writeText){navigator.clipboard.writeText(t).then(done,fallback)}else fallback();
 function fallback(){var a=document.createElement('textarea');a.value=t;document.body.appendChild(a);a.select();
  try{document.execCommand('copy');done()}catch(e){toast('Copy failed — select it manually.')}document.body.removeChild(a)}
}
function copyBoth(btn){
 var u=$('uuid').textContent.trim(), k=$('tok').textContent.trim();
 if(k.indexOf('…')>=0||u.indexOf('PLT-')!==0){toast('Token is hidden on this network. Join the Plantae-Hub Wi-Fi first.');return}
 var t=u+' '+k;
 function done(){var o=btn.textContent;btn.textContent='Copied both';setTimeout(function(){btn.textContent=o},1600)}
 function fallback(){var a=document.createElement('textarea');a.value=t;document.body.appendChild(a);a.select();
  try{document.execCommand('copy');done()}catch(e){toast('Copy failed — copy each code separately.')}document.body.removeChild(a)}
 if(navigator.clipboard&&navigator.clipboard.writeText){navigator.clipboard.writeText(t).then(done,fallback)}else fallback();
}
/* err() is handed the SERVER's own explanation when there is one. Every
   failure used to collapse into one canned "engine was busy" line, which sent
   people hunting for wiring faults that were never there. */
/* Device PIN: sent as a header on every request. Kept in this browser after
   it is typed once; asked for again only if the device refuses it. */
function pinGet(){try{return localStorage.getItem('plantae_pin')||''}catch(e){return ''}}
function pinHdr(x){var p=pinGet();if(p)x.setRequestHeader('X-Plantae-Pin',p)}
function pinAsk(){var p=prompt('Enter the 6-digit device PIN. It is shown on the Pairing tab when you are connected to the device\'s own Wi-Fi, and printed on the USB console at start-up.');
 if(!p)return false;p=p.replace(/\D/g,'');if(p.length!==6){alert('The PIN has 6 digits.');return false}
 try{localStorage.setItem('plantae_pin',p)}catch(e){}return true}
function get(u,cb,err,tmo,_r){
 var x=new XMLHttpRequest();x.open('GET',u,true);x.timeout=tmo||9000;pinHdr(x);
 x.onload=function(){
  if(x.status===401&&!_r){if(pinAsk())return get(u,cb,err,tmo,1);if(err)err('PIN needed');return}
  if(x.status>=200&&x.status<300){try{cb(JSON.parse(x.responseText))}catch(e){if(err)err('the device sent a reply this page could not read')}}
  else{var m='';try{m=(JSON.parse(x.responseText)||{}).error||''}catch(e){}
       if(err)err(m||('the device replied HTTP '+x.status))}};
 x.ontimeout=function(){if(err)err('the device did not answer in time')};
 x.onerror=function(){if(err)err('the connection to the device dropped')};
 x.send();
}
function post(u,cb,err,_r){
 var x=new XMLHttpRequest();x.open('POST',u,true);x.timeout=45000;pinHdr(x);
 x.onload=function(){var d=null;try{d=JSON.parse(x.responseText)}catch(e){}
  if(x.status===401&&!_r){if(pinAsk())return post(u,cb,err,1);if(err)err(d,401);return}
  if(x.status>=200&&x.status<300)cb(d||{});else if(err)err(d,x.status)};
 x.onerror=x.ontimeout=function(){if(err)err(null,'network')};x.send();
}

/* ---- live ---- */
/* ---- live view -----------------------------------------------------
   Built once, then updated in place. Rebuilding the cards on every poll
   (which is what this used to do) destroys and recreates the DOM several
   times a minute -- that is the flicker that reads as "stop motion".
   -------------------------------------------------------------------- */
var liveNodes = -1;          // how many cards are currently built
var liveDisp  = [];          // what each card is CURRENTLY showing
var liveTarget= [];          // what it is easing toward
var liveHist  = [];          // rolling history per node, for the sparkline
var liveSeq   = [];          // last sequence number seen per node
var LIVE_HIST = 90;
var liveRefNode = -1;    // which channel holds the reference resistor

function nodeStateLabel(z){
 if(z===-2) return ['Needs calibration','warn','CAL'];
 if(z===-3) return ['Estimated — outside calibrated range','warn','RANGE'];
 if(z===-4) return ['Reference is ambiguous','bad','AMBIG'];
 if(z<0)    return ['No contact','bad','OPEN'];
 return ['Measuring','ok','LIVE'];
}

/* Rebuild the cards only when the device reports a different node count.
   A node added on the device therefore appears here on its own, with no
   reload and nothing to configure. */
function buildLiveCards(nodes){
 var h=['<div class="grid">'];
 nodes.forEach(function(n,i){
  h.push('<div class="stat" id="nd'+i+'">'+
          '<div class="k"><span id="ndk'+i+'">'+esc(n.name||('Node '+(i+1)))+'</span> '+
          '<span id="ndt'+i+'"></span></div>'+
          '<div class="v num" id="ndv'+i+'">&mdash;</div>'+
          '<canvas class="spark" id="ndc'+i+'" height="34"></canvas>'+
          '<div class="s" id="nds'+i+'"></div>'+
         '</div>');
 });
 h.push('</div>');
 $('nodes').innerHTML=h.join('');
 liveNodes=nodes.length;
 for(var i=0;i<nodes.length;i++){
  if(liveHist[i]===undefined) liveHist[i]=[];
  if(liveDisp[i]===undefined) liveDisp[i]=null;
 }
}

/* ---- readings chart --------------------------------------------------
   Valid readings from the first node, kept in this page only, since it
   was opened. Nothing is drawn across a refused reading: the pen lifts. */
var trendPts=[], trendSeq=null, trendBase=null, TREND_MAX=1800, trendLogged=0, trendLogTried=false;

/* The device writes a reading to its own storage every few seconds. Loading
   that file fills the chart with what was measured before this page was
   opened, with no internet involved. Only rows from the current power-up are
   used: the log stamps rows with seconds since start-up, and that clock
   starts again at every boot, so older rows cannot be placed in time. */
function loadTrendLog(){
 if(trendLogTried) return; trendLogTried=true;
 get('/health',function(hh){
  var up=(+hh.uptime_ms||0)/1000; if(!(up>0)) return;
  var x=new XMLHttpRequest(); x.open('GET','/download_log',true); x.timeout=20000;
  x.onload=function(){
   if(x.status<200||x.status>=300) return;
   var rows=x.responseText.split('\n'), got=[], prev=Infinity;
   for(var i=rows.length-1;i>=1;i--){
    var c=rows[i].split(','); if(c.length<3) continue;
    var u=+c[0]; if(!isFinite(u)||+c[1]!==0) continue;
    if(u>up+5||u>=prev) break;            /* an earlier boot starts here */
    prev=u;
    var z=+c[2];
    got.push({t:Date.now()-(up-u)*1000, z:(z>0)?z:null});
    if(got.length>=1200) break;
   }
   if(!got.length) return;
   got.reverse();
   var first=trendPts.length?trendPts[0].t:Infinity;
   got=got.filter(function(q){return q.t<first-1000});
   trendLogged=got.length;
   trendPts=got.concat(trendPts);
   if(trendPts.length>TREND_MAX) trendPts=trendPts.slice(trendPts.length-TREND_MAX);
   drawTrend();
  };
  x.send();
 });
}
function trendPush(n){
 if(trendSeq===n.sequence) return;
 trendSeq=n.sequence;
 trendPts.push({t:Date.now(), z:(n.z>0)?+n.z:null});
 if(trendPts.length>TREND_MAX) trendPts.shift();
 trendBase=(n.baseline_ohm!=null&&+n.baseline_ohm>0)?+n.baseline_ohm:null;
 drawTrend();
}
function drawTrend(){
 var c=$('trend'); if(!c) return;
 var w=c.clientWidth, h=c.clientHeight; if(!w||!h) return;
 if(c.width!==w*2||c.height!==h*2){ c.width=w*2; c.height=h*2; }
 var g=c.getContext('2d'); g.setTransform(2,0,0,2,0,0); g.clearRect(0,0,w,h);
 var cs=getComputedStyle(document.documentElement);
 var acc=cs.getPropertyValue('--accent').trim()||'#059669';
 var ink=cs.getPropertyValue('--ink3').trim()||'#64748b';
 var ok=trendPts.filter(function(q){return q.z!==null});
 var note=$('trendNote');
 if(!ok.length){ if(note) note.textContent='Waiting for the first valid reading.'; return; }
 var L=58,R=10,T=10,B=22, pw=w-L-R, ph=h-T-B;
 var lo=Infinity, hi=-Infinity;
 ok.forEach(function(q){ if(q.z<lo)lo=q.z; if(q.z>hi)hi=q.z; });
 if(trendBase!==null){ lo=Math.min(lo,trendBase); hi=Math.max(hi,trendBase); }
 var pad=Math.max((hi-lo)*0.15, hi*0.004); lo-=pad; hi+=pad;
 var t0=trendPts[0].t, t1=Math.max(trendPts[trendPts.length-1].t, t0+1000);
 function X(t){return L+((t-t0)/(t1-t0))*pw}
 function Y(z){return T+(1-(z-lo)/(hi-lo))*ph}
 g.font='11px system-ui,sans-serif'; g.fillStyle=ink; g.strokeStyle='rgba(100,116,139,.22)'; g.lineWidth=1;
 [hi-pad,(hi+lo)/2,lo+pad].forEach(function(v){
  var y=Y(v); g.beginPath(); g.moveTo(L,y); g.lineTo(w-R,y); g.stroke();
  g.textAlign='right'; g.fillText(ohm(v),L-6,y+4);
 });
 function clock(t){return new Date(t).toLocaleTimeString([], {hour:'2-digit',minute:'2-digit',second:'2-digit'})}
 g.textAlign='left'; g.fillText(clock(t0),L,h-6);
 g.textAlign='right'; g.fillText(clock(t1),w-R,h-6);
 if(trendBase!==null){
  var by=Y(trendBase); g.save(); g.setLineDash([6,4]); g.strokeStyle='#f59e0b'; g.lineWidth=1.4;
  g.beginPath(); g.moveTo(L,by); g.lineTo(w-R,by); g.stroke(); g.restore();
  g.fillStyle='#b45309'; g.textAlign='right'; g.fillText('baseline '+ohm(trendBase),w-R-4,by-5);
 }
 g.strokeStyle=acc; g.lineWidth=1.8; g.lineJoin='round'; g.beginPath();
 var pen=false;
 trendPts.forEach(function(q){
  if(q.z===null){ pen=false; return; }
  var x=X(q.t), y=Y(q.z);
  if(pen) g.lineTo(x,y); else g.moveTo(x,y);
  pen=true;
 });
 g.stroke();
 if(ok.length===1){ g.fillStyle=acc; g.beginPath(); g.arc(X(ok[0].t),Y(ok[0].z),3,0,6.3); g.fill(); }
 if(note){
  var refused=trendPts.length-ok.length;
  note.textContent=ok.length+' reading'+(ok.length>1?'s':'')+
   (trendLogged?', '+trendLogged+' of the points loaded from the device\u2019s own log since it was switched on':' since this page was opened')+
   (refused?', '+refused+' refused (shown as gaps)':'')+'.';
 }
}
window.addEventListener('resize',function(){drawTrend()});

/* ---- formulas, with the numbers of the latest reading ------------------- */
function fillFormulas(n){
 var f1=$('fx1'), f2=$('fx2'), f3=$('fx3'), f4=$('fx4'); if(!f1) return;
 if(f4){
  var sg=(n.sigma_pct!=null&&isFinite(+n.sigma_pct))?+n.sigma_pct:null;
  if(n.z>0&&sg!==null){
   var u=Math.sqrt(1*1+sg*sg);
   f4.textContent='Now: tol = 1 %, s = '+sg.toFixed(2)+' % gives u = '+u.toFixed(2)+' %, so R = '+ohm(+n.z)+' \u00B1 '+ohm(+n.z*u/100)+'.';
  } else f4.textContent='Not available: there is no valid reading with a measured scatter.';
 }
 var mv=(n.vpp!=null&&+n.vpp>0)?(+n.vpp).toFixed(1)+' mV':null;
 if(n.z>0) f1.textContent='Now: V = '+mv+' gives R = '+ohm(+n.z)+'.';
 else if(n.range_min_ohm>0&&n.range_max_ohm>0)
  f1.textContent='Now: V = '+(mv||'no signal')+' is outside the calibration ('+ohm(+n.range_min_ohm)+' to '+ohm(+n.range_max_ohm)+'), so no resistance is calculated.';
 else f1.textContent='Now: no calibration is stored, so no resistance is calculated.';
 var k=(n.temp_coeff_per_c!=null)?+n.temp_coeff_per_c:null;
 if(n.temperature_c!=null&&n.z_comp25!=null&&n.z>0)
  f2.textContent='Now: R = '+ohm(+n.z)+', T = '+(+n.temperature_c).toFixed(1)+' \u00B0C, k = '+k+' gives R25 = '+ohm(+n.z_comp25)+'.';
 else f2.textContent='Not applied: no confirmed temperature sensor'+(k!==null?' (k is set to '+k+' per degree)':'')+'.';
 if(n.z>0&&n.baseline_ohm!=null&&+n.baseline_ohm>0&&n.stress_pct!=null)
  f3.textContent='Now: R = '+ohm(+n.z)+', baseline = '+ohm(+n.baseline_ohm)+' gives '+((+n.stress_pct)>=0?'+':'')+(+n.stress_pct).toFixed(1)+' %.';
 else f3.textContent='Not available yet: the baseline is still being learned ('+(n.baseline_samples||0)+' readings so far).';
}

/* ---- ready check ---------------------------------------------------------
   Everything a presenter needs to know before relying on the number, each
   line from what the device itself reports. */
var readyFx=null, readyWifi=null, readyAt=0;
function readyTag(ok,txt){return '<span class="tag '+(ok===true?'ok':ok===false?'bad':'warn')+'">'+txt+'</span>'}
function renderReady(d){
 var box=$('ready'); if(!box) return;
 if(Date.now()-readyAt>10000){
  readyAt=Date.now();
  get('/fixture_status',function(f){readyFx=f});
  get('/wifi_status',function(w){readyWifi=w});
 }
 var n=(d.nodes||[])[0]||{}, h='';
 h+=row('Converter (ADS1115)', d.ads_connected?readyTag(true,'OK')+' answering':readyTag(false,'FAULT')+' not found on the I2C wires');
 if(n.range_min_ohm>0&&n.range_max_ohm>0)
  h+=row('Calibration', readyTag(true,'OK')+' '+ohm(+n.range_min_ohm)+' to '+ohm(+n.range_max_ohm)+
     (readyFx&&readyFx.points?' from '+readyFx.points+' references':''));
 else h+=row('Calibration', readyTag(false,'NONE')+' no calibration is stored, so no resistance can be shown');
 if(n.z>0) h+=row('Reading', readyTag(true,'OK')+' '+ohm(+n.z));
 else if(n.z===-3&&n.range_side==='above') h+=row('Reading', readyTag(null,'HIGH')+' above the calibrated range, or the probes are not touching');
 else if(n.z===-3&&n.range_side==='below') h+=row('Reading', readyTag(null,'LOW')+' below the calibrated range, or the probes are touching each other');
 else h+=row('Reading', readyTag(false,'NONE')+' '+esc(nodeStateLabel(n.z)[0]));
 if(d.warm_up){ var s=Math.max(0,Math.round((d.warmup_remaining_ms||0)/1000));
  h+=row('Warm-up', readyTag(null,'WAIT')+' settling for another '+(s>=60?Math.floor(s/60)+' min '+(s%60)+' s':s+' s')); }
 else h+=row('Warm-up', readyTag(true,'OK')+' settled');
 h+=row('Temperature', n.temperature_c!=null?readyTag(true,'OK')+' '+(+n.temperature_c).toFixed(1)+' \u00B0C, readings corrected'
       :readyTag(null,'OFF')+' no confirmed sensor, readings are not temperature corrected');
 if(readyWifi){
  h+=row('Wi-Fi', readyWifi.connected?readyTag(true,'OK')+' '+esc(readyWifi.ssid)+' ('+readyWifi.rssi+' dBm)'
        :readyTag(null,'OFF')+' not joined to a network; the device\u2019s own Plantae-Hub network still works');
  h+=row('Cloud upload', readyWifi.cloud_configured
        ? (d.telemetry_state==='ok'||(d.telemetry_idle_s>=0&&d.telemetry_idle_s<120)?readyTag(true,'OK')+' uploading':readyTag(null,'WAIT')+' set up, state: '+esc(d.telemetry_state||'unknown'))
        : readyTag(null,'OFF')+' not set up, so nothing reaches the web dashboard. This page works without it.');
 }
 box.innerHTML=h;
}

function renderAir(d){
 var c=$('airCard'), r=$('airRows'); if(!c||!r) return;
 if(!d||d.air_sensor==null||d.air_temp_c==null){ c.style.display='none'; return; }
 c.style.display='';
 function row(a,b){return '<tr><td>'+a+'</td><td style="text-align:right;font-weight:700">'+b+'</td></tr>'}
 r.innerHTML=row('Air temperature',(+d.air_temp_c).toFixed(1)+' \u00B0C')+
  row('Relative humidity',(+d.air_rh_pct).toFixed(0)+' %')+
  (d.air_vpd_kpa!=null?row('Air VPD',(+d.air_vpd_kpa).toFixed(2)+' kPa'):'');
}
function renderStatus(n){
 var w=$('stWord'); if(!w) return;
 var s=n&&n.status; if(!s||!s.word){ w.textContent='\u2014'; w.className='stword idle'; return; }
 var cls={healthy:'good',well_watered:'good',thirsty:'warn',water_stress:'warn',not_recovering:'warn',
  drought:'bad',overwatered:'bad',tissue_damage:'bad'}[s.key]||'idle';
 w.textContent=s.word; w.className='stword '+cls;
 $('stDetail').textContent=s.detail||'';
 $('stAction').textContent=s.action||'';
 var f=[];
 if(s.reference_ohm!=null) f.push('Healthy level: '+ohm(+s.reference_ohm)+(s.temperature_corrected?' (temperature-corrected)':''));
 if(s.change_pct!=null) f.push('now '+((+s.change_pct)>=0?'+':'')+(+s.change_pct).toFixed(1)+' %');
 f.push('soil: '+s.soil+(s.soil_source==='grower'?' (you said so)':s.soil_source==='probe'?' (probe)':''));
 $('stFoot').textContent=f.join(' \u00B7 ')+'. The limits used are provisional until checked on this crop.';
}
var pumpState=null;
function pumpShow(d){
 pumpState=d; var m=$('pumpMsg'), t=$('pumpToggle'); if(!m||!t) return;
 t.textContent=d.enabled?'Turn off':'Turn on';
 m.textContent=(d.enabled?'On. ':'Off. ')+(d.running?'Pump is running now. ':'')+
  'Each run '+d.run_sec+' s, at least '+d.gap_min+' min apart, at most '+d.max_day+' a day. '+
  'Runs in the last day: '+d.runs_today+'.'+
  (d.last_run_min_ago!=null?' Last run '+d.last_run_min_ago+' min ago ('+d.last_reason+').':'');
}
function pumpLoad(){get('/pump',pumpShow,function(){})}
function pumpToggle(){
 var on=!(pumpState&&pumpState.enabled);
 if(on&&!confirm('Let the device run the pump by itself when the plant reads thirsty? Check the hose and tray first.')) return;
 get('/pump?enable='+(on?1:0),function(d){pumpShow(d);toast(on?'Automatic watering on.':'Automatic watering off.')},function(e){toast('Not changed: '+e+'.')});
}
function pumpTest(){get('/pump?test=1',function(d){pumpShow(d);toast('Pump running.')},function(e){toast('Not started: '+e+'.')})}
function pumpStop(){get('/pump?stop=1',function(d){pumpShow(d);toast('Pump stopped.')},function(e){toast('Failed: '+e+'.')})}
setTimeout(pumpLoad,1500);
setInterval(pumpLoad,20000);
function setHealthy(){
 if(!confirm('Use the plant\'s present reading as its healthy level? Do this when it is watered and looks well.')) return;
 get('/plant_ref?set=1',function(){toast('Healthy level saved.')},function(e){toast('Not saved: '+e+'.')});
}
function soilSay(st){get('/soil_check?state='+st,function(){toast('Noted: soil is '+st+'.')},function(e){toast('Not saved: '+e+'.')})}
function trimShow(d){
 var m=$('trimMsg'); if(!m) return;
 var pc=+d.trim_pct||0;
 m.textContent=(Math.abs(pc)<0.0005)?'No trim applied.':
  'Trim applied: signal '+(pc>=0?'+':'')+pc.toFixed(2)+' %'+(d.ref_ohms>0?' (set with '+ohm(+d.ref_ohms)+')':'')+
  (d.spread_pct!=null?', scatter while measuring '+(+d.spread_pct).toFixed(2)+' %':'')+'.';
}
function trimNow(){
 var v=parseFloat($('trimOhms').value);
 if(!(v>0)){toast('Type the value of the resistor on the probes, in ohms.');return}
 var m=$('trimMsg'); if(m) m.textContent='Measuring\u2026';
 get('/trim?ohms='+encodeURIComponent(v),function(d){trimShow(d);toast('Trim set.')},
  function(e){if(m)m.textContent='Not trimmed: '+e+'.';},40000);
}
function trimClear(){get('/trim?clear=1',function(d){trimShow(d);toast('Trim removed.')},function(e){toast('Could not remove: '+e)})}
function restoreFixture(inp){
 var f=inp.files&&inp.files[0]; if(!f) return;
 if(!confirm('Replace the stored calibration with this backup?')){ inp.value=''; return; }
 var r=new FileReader();
 r.onload=function(){
  var x=new XMLHttpRequest(); x.open('POST','/fixture_restore',true); x.timeout=20000; pinHdr(x);
  x.setRequestHeader('Content-Type','text/plain');
  x.onload=function(){
   var d={}; try{d=JSON.parse(x.responseText)}catch(e){}
   if(x.status>=200&&x.status<300&&d.ok){ toast('Calibration restored: '+d.points+' references.'); loadFixture(); }
   else toast('Not restored: '+(d.error||('the device replied HTTP '+x.status))+'.');
  };
  x.onerror=x.ontimeout=function(){toast('Not restored: the device did not answer.')};
  x.send(String(r.result));
  inp.value='';
 };
 r.readAsText(f);
}

/* ---- "Measure now", offered while the instrument is warming up ----------
   Warm-up never blocks a measurement; it only makes one noisier. This takes
   the next reading on purpose and says so, with its own measured scatter. */
function measureNow(){
 var out=$('warmNow'); if(out) out.textContent='Measuring\u2026';
 go('live');
 get('/live',function(d){
  var n=(d.nodes||[])[0];
  if(!out) return;
  if(!n){ out.textContent='No node is reporting.'; return; }
  if(n.z>0){
   out.textContent='Measured now: '+ohm(+n.z)+
    ((n.sigma_pct!=null&&isFinite(+n.sigma_pct)&&+n.sigma_pct>0)?' \u00B1 '+(+n.sigma_pct).toFixed(2)+' %':'')+
    (d.warm_up?' (taken during warm-up, so expect more scatter than normal)':'');
  } else if(n.z===-3&&n.range_side==='above'){
   out.textContent='Measured now: above the calibrated range, or the probes are not touching the plant.';
  } else if(n.z===-3&&n.range_side==='below'){
   out.textContent='Measured now: below the calibrated range, or the probes are touching each other.';
  } else {
   out.textContent='Measured now: '+nodeStateLabel(n.z)[0]+'.';
  }
 },function(m){ if(out) out.textContent='Could not measure: '+m+'.'; });
}

function drawSpark(i){
 var c=$('ndc'+i); if(!c) return;
 var w=c.clientWidth||220, h=34;
 if(c.width!==w*2){ c.width=w*2; c.height=h*2; }
 var g=c.getContext('2d'); g.setTransform(2,0,0,2,0,0); g.clearRect(0,0,w,h);
 var d=liveHist[i]||[]; if(d.length<2) return;
 var lo=Math.min.apply(null,d), hi=Math.max.apply(null,d);
 if(!(hi>lo)){ lo-=1; hi+=1; }
 var pad=(hi-lo)*0.15; lo-=pad; hi+=pad;
 g.beginPath();
 d.forEach(function(v,k){
  var x=k*(w/(LIVE_HIST-1)), y=h-((v-lo)/(hi-lo))*h;
  k?g.lineTo(x,y):g.moveTo(x,y);
 });
 g.strokeStyle=getComputedStyle(document.documentElement).getPropertyValue('--accent').trim()||'#059669';
 g.lineWidth=1.6; g.lineJoin='round'; g.stroke();
 /* soft fill under the trace, so a flat line still reads as "alive" */
 g.lineTo((d.length-1)*(w/(LIVE_HIST-1)),h); g.lineTo(0,h); g.closePath();
 g.globalAlpha=.10; g.fillStyle=g.strokeStyle; g.fill(); g.globalAlpha=1;
}

/* Ease the printed number toward its target. Readings arrive roughly
   every 600 ms; without this the digits jump in steps. */
function easeLive(){
 for(var i=0;i<liveNodes;i++){
  var t=liveTarget[i];
  if(t===undefined||t===null||!(t>0)) continue;
  if(liveDisp[i]===null||!(liveDisp[i]>0)) liveDisp[i]=t;
  var d=t-liveDisp[i];
  if(Math.abs(d)>Math.max(t*0.0004,0.02)) liveDisp[i]+=d*0.22; else liveDisp[i]=t;
  var e=$('ndv'+i); if(e) e.textContent=ohm(liveDisp[i]);
 }
 requestAnimationFrame(easeLive);
}
requestAnimationFrame(easeLive);

/* Keep every node dropdown in step with what the device actually has.
   Called on load and whenever the live view sees the count change. */
function syncNodeSelectors(){
 get('/live',function(d){
  var n=(d.nodes||[]).length; if(!n) return;
  nodeCount=n;
  ['calNode','cropNode','obsNode','fxNode'].forEach(function(id){
   var sel=$(id); if(!sel) return;
   if(sel.options.length===n) return;
   var keep=sel.value;
   sel.innerHTML='';
   for(var i=0;i<n;i++){
    var o=document.createElement('option'); o.value=i; o.textContent='Node '+(i+1);
    sel.appendChild(o);
   }
   if(keep!==''&&+keep<n) sel.value=keep;
  });
 });
}


/* Fleet common mode and per-plant residual. Everything here is null until the
   device says otherwise -- below quorum there is genuinely no common mode to
   report, and a zero would read as "no shared movement", which is a different
   and false claim. */
function pct(v,dp){ if(v==null||!isFinite(+v)) return '\u2014';
 var n=+v; return (n>=0?'+':'')+n.toFixed(dp===undefined?2:dp)+' %'; }

function renderFleet(nodes){
 var box=$('fleetBox'), head=$('fleetHead'); if(!box||!head) return;
 var n0=nodes[0]||{};
 var q=+(n0.fleet_quorum||0), need=+(n0.fleet_min_quorum||3);
 if(!(q>=need)){
  head.innerHTML='<div class="zone"><div class="zl">Not enough plants</div>'+
     '<div class="zv">'+q+' of '+need+' reporting</div>'+
     '<div class="zs">A fleet this small cannot tell a plant apart from the '+
     'weather, so nothing is subtracted and no shared figure is shown.</div></div>';
 } else {
  head.innerHTML='<div class="zone"><div class="zl">Shared movement (median of '+q+' plants)</div>'+
     '<div class="zv">'+pct(n0.fleet_common_pct)+'</div>'+
     '<div class="zs">removed from every plant below</div></div>';
 }
 var h='';
 nodes.forEach(function(n,i){
  var name=esc(n.name||('Node '+(i+1)));
  var own = (n.fleet_rel_pct!=null) ? pct(n.fleet_rel_pct) : null;
  var raw = (n.stress_pct!=null)    ? pct(n.stress_pct)    : null;
  var why='';
  if(own===null){
   if(!(n.z>0)) why='no reading';
   else if(!(+(n.baseline_samples||0)>=200)) why='baseline still building ('+(+(n.baseline_samples||0))+'/200)';
   else if(i===+(liveRefNode)) why='reference resistor \u2014 does not vote';
   else why='not counted this cycle';
  }
  h+=row(name+' &mdash; this plant alone',
         own!==null ? own : '<span class="tag">'+esc(why)+'</span>')+
     row('&nbsp;&nbsp;raw rise from its own baseline', raw!==null?raw:'\u2014');
 });
 box.innerHTML=h;

 var rb=$('rhythmBox'); if(!rb) return;
 var r='';
 nodes.forEach(function(n,i){
  var name=esc(n.name||('Node '+(i+1)));
  var days=+(n.diurnal_days||0), need2=+(n.diurnal_days_needed||3);
  var rej=+(n.diurnal_rejected_days||0);
  if(days<need2){
   r+=row(name,'<span class="tag">'+days+' of '+need2+' clean days'+
          (rej?', '+rej+' rejected':'')+'</span>');
  } else {
   var ratio=(n.diurnal_ratio!=null)?(+n.diurnal_ratio):null;
   var cls=(ratio!=null&&ratio<0.5)?' warn':' ok';
   r+=row(name+' &mdash; last swing vs its habit',
          ratio!=null
            ? '<span class="tag'+cls+'">'+(ratio*100).toFixed(0)+' % of usual</span>'
            : '<span class="tag">waiting for today to close</span>')+
      row('&nbsp;&nbsp;usual swing',
          n.diurnal_habit_pct!=null?(+n.diurnal_habit_pct).toFixed(1)+' %':'\u2014')+
      row('&nbsp;&nbsp;night low vs usual night low',
          n.trough_rise_pct!=null?pct(n.trough_rise_pct,1):'\u2014')+
      row('&nbsp;&nbsp;high / low seen today',
          (n.diurnal_peak_hour!=null?String(n.diurnal_peak_hour).padStart(2,'0')+':00':'\u2014')+
          ' / '+
          (n.diurnal_trough_hour!=null?String(n.diurnal_trough_hour).padStart(2,'0')+':00':'\u2014')+
          ' local');
  }
 });
 rb.innerHTML=r;
}

function tick(){
 get('/live',function(d){
  $('netDot').className='dot'+(d.ok?' on':'');
  var tb=$('teleBar');
  if(tb){
   var st=d.telemetry_state, idle=d.telemetry_idle_s, cyc=d.telemetry_nodata_cycles||0;
   /* One rejected cycle is routine. Persisting is not. */
   var bad = (st==='no_valid_reading'&&cyc>20)||st==='error'||
             (st==='offline'&&idle>300)||(st==='not_configured');
   tb.hidden=!bad;
   if(bad){
    var mins = (idle==null||idle<0) ? null : Math.round(idle/60);
    var why = (st==='no_valid_reading' && d.electrode_dc)
       ? 'The amplifier is saturated: the two needles are making their own steady voltage ('+d.afe_offset_mv+' mV at the amplifier output), so the test signal cannot get through. Fit a 10 \u00b5F capacitor in series with one needle wire, or replace the needles with a matching pair.'
       : st==='no_valid_reading'
       ? 'Every reading is being rejected, so nothing is being uploaded. The signal is outside the calibrated range — check the probe, the electrodes and the reference resistor.'
       : st==='error' ? 'The upload is failing. Open System for the error.'
       : st==='offline' ? 'No Wi-Fi, so readings are queued on the device.'
       : 'No cloud credentials are set, so nothing is being uploaded.';
    $('teleTitle').textContent = (st==='no_valid_reading') ? (d.electrode_dc ? 'Not recording — amplifier saturated by the needles' : 'Not recording — readings rejected') : 'Not recording';
    $('teleMsg').innerHTML = why + (mins===null ? ' Nothing has uploaded yet this boot.'
        : ' Last upload <b>'+(mins<1?'under a minute':mins+' min')+'</b> ago.');
   }
  }
  var wb=$('warmBar');
  if(wb){
   wb.hidden = !d.warm_up;
   if(d.warm_up){
    var s=Math.max(0,Math.round((d.warmup_remaining_ms||0)/1000));
    $('warmLeft').textContent = s>=60 ? (Math.floor(s/60)+' min '+(s%60)+' s') : (s+' s');
   }
  }
  liveRefNode = (d.drift_ref_node!=null) ? +d.drift_ref_node : -1;
  var nodes=d.nodes||[];

  /* A node appearing (or disappearing) on the device rebuilds the cards. */
  if(nodes.length!==liveNodes){ buildLiveCards(nodes); syncNodeSelectors(); }

  nodes.forEach(function(n,i){
   var st=nodeStateLabel(n.z);
   if(n.z===-3 && n.range_side==='above') st=['Above the calibrated range, or the probes are not touching the plant','warn','HIGH'];
   if(n.z===-3 && n.range_side==='below') st=['Below the calibrated range, or the probes are touching each other','warn','LOW'];
   var tag=$('ndt'+i); if(tag) tag.innerHTML='<span class="tag '+st[1]+'">'+st[2]+'</span>';
   var k=$('ndk'+i); if(k) k.textContent=n.name||('Node '+(i+1));

   /* Ease toward the SMOOTHED ohms. n.z stays the raw value and is what the
      sparkline and the logs use -- the headline figure is the one a person
      reads, and it has to hold still long enough to be read. */
   var zShow = (n.z_display!=null && n.z_display>0) ? n.z_display : n.z;
   if(n.z>0){
    liveTarget[i]=zShow;
    /* Write the value directly as well as easing toward it. Browsers pause
       requestAnimationFrame on a hidden or backgrounded tab, so easing alone
       would leave the number stale; this way the poll always updates it and
       the easing is only there to make the movement smooth. */
    if(liveDisp[i]===null||!(liveDisp[i]>0)){
     liveDisp[i]=zShow;
     var e0=$('ndv'+i); if(e0) e0.textContent=ohm(zShow);
    }
    /* Only extend the trace on a genuinely NEW reading, so a fast poll
       does not stretch the same sample across the whole sparkline. */
    if(liveSeq[i]!==n.sequence){
     liveSeq[i]=n.sequence;
     liveHist[i].push(n.z);
     if(liveHist[i].length>LIVE_HIST) liveHist[i].shift();
     drawSpark(i);
    }
   } else {
    liveTarget[i]=null; liveDisp[i]=null;
    /* A refused reading still gets a number, marked as an estimate.
       A bare dash cannot distinguish "probe fell off" from "resistor is just
       below the calibrated span", which is the single most confusing state
       during bring-up. The tilde says plainly that this came from the fitted
       model rather than the curve, and nothing downstream logs it. */
    var e=$('ndv'+i);
    if(e){
     if(n.z_estimate!=null && +n.z_estimate>0) e.textContent='≈ '+ohm(+n.z_estimate);
     else if(n.z===-3 && n.range_side==='above' && +n.range_max_ohm>0) e.textContent='> '+ohm(+n.range_max_ohm);
     else if(n.z===-3 && n.range_side==='below' && +n.range_min_ohm>0) e.textContent='< '+ohm(+n.range_min_ohm);
     else e.textContent='—';
    }
   }

   var sub=$('nds'+i);
   if(sub){
    var bits=[st[0]];
    /* Show the smoothed millivolts. The raw figure is still in n.vpp and is
       what gets logged; this readout exists to be read by a person, and a
       number wandering 2 % between refreshes cannot be read at all. */
    var mv = (n.vpp_display!=null) ? n.vpp_display : n.vpp;
    if(mv!=null) bits.push((+mv).toFixed(3)+' mV');
    if(n.sigma_pct!=null&&isFinite(+n.sigma_pct)) bits.push('±'+(+n.sigma_pct).toFixed(2)+' %');
    /* Say when a value was SNAPPED to a calibration anchor rather than
       measured. The snap fires within 0.75 % of a stored anchor voltage, which
       is right while the curve is fresh -- but once the curve has drifted, the
       anchor no longer matches reality and noise occasionally pushes a reading
       into that window, turning smooth drift into a discrete jump to a
       suspiciously round number (33000.0 exactly, on a 33 k that was otherwise
       resolving to 31200). An operator has to be able to see that happen. */
    /* Only say "snapped" when the firmware actually replaced the value with a
       stored reference. matched_reference_ohms is set whenever a nearest
       reference was identified, which happens on ordinary interpolated
       readings too -- keying the label off it claimed a snap that had not
       occurred (z 32979.2 while the label read "snapped to ref 33 kΩ"). */
    if(n.resolve_method==='anchor' && n.matched_reference_ohms!=null && +n.matched_reference_ohms>0)
      bits.push('snapped to ref '+ohm(+n.matched_reference_ohms));
    sub.textContent=bits.join(' · ');
   }
  });

  renderFleet(nodes);
  renderAir(d);
  renderStatus(nodes[0]);

  var n0=nodes[0]||{};
  if(nodes.length){ trendPush(n0); fillFormulas(n0); }
  renderReady(d);

  /* Layer profile. Only the periodic sweep fills these, so they stay blank
     until one has run and the fixture reference exists. */
  if(n0.layer_outer_ohm!=null && !(n0.z>0)){
   $('layers').innerHTML='<tr><td colspan="2" style="color:var(--ink3);text-align:center;padding:16px">'+
    'No valid reading right now, so there is no layer profile to show.</td></tr>';
   $('layerNote').innerHTML='';
  } else if(n0.layer_outer_ohm!=null){
   $('layers').innerHTML=
    row('Outer &mdash; around the cells',ohm(n0.layer_outer_ohm))+
    row('Middle &mdash; membrane',ohm(n0.layer_middle_ohm))+
    row('Inner &mdash; into the cells',ohm(n0.layer_inner_ohm))+
    row('Outer / inner',(+n0.layer_ratio).toFixed(3))+
    row('Current getting in',(+n0.layer_penetration_pct).toFixed(1)+' %');
   $('layerNote').innerHTML='<p class="note" style="margin-top:10px">'+esc(n0.layer_verdict||'')+'</p>';
  } else {
   $('layers').innerHTML='<tr><td colspan="2" style="color:var(--ink3);text-align:center;padding:16px">'+
    'Waiting for a frequency sweep. Characterise the fixture first: Calibrate &rarr; Membrane capacitance, where two or more known resistors are captured.</td></tr>';
   $('layerNote').innerHTML='';
  }

  $('acq').innerHTML=
   row('Soil wetness',(d.soil!=null?d.soil+' %':'—'))+
   row('Temperature',(n0.temperature_c!=null
        ? (+n0.temperature_c).toFixed(2)+' °C'
        : '<span class="tag warn">no sensor</span> readings not temperature corrected'))+
   row('At 25 °C',(n0.z_comp25!=null?ohm(n0.z_comp25):'—'))+
   row('Excitation',(d.test_frequency_hz||'—')+' Hz')+
   row('Signal quality',(n0.quality_pct!=null?(+n0.quality_pct).toFixed(0)+' %':'—'))+
   row('Uncertainty',(n0.noise_mv!=null?'±'+(+n0.noise_mv).toFixed(3)+' mV':'—'))+
   row('PGA gain index',(n0.gain_index!=null?n0.gain_index:'—'))+
   row('Cycle time',(n0.measure_duration_ms!=null?n0.measure_duration_ms+' ms':'—'))+
   row('Nodes reporting',nodes.length);
 },function(){$('netDot').className='dot'});
}
function row(k,v){return '<tr><td>'+k+'</td><td>'+v+'</td></tr>'}

/* ---- settings / pairing ---- */
function loadSettings(){
 get('/get_settings?reveal=1',function(d){
  $('uuid').textContent=d.c_uuid||'—';
  $('tok').textContent=d.c_tok||'—';
  $('tok').className='v'+(d.c_tok_revealed?'':' masked');
  $('tokWarn').className='msg warn'+(d.c_tok_revealed?'':' on');
  $('tokBtn').disabled=!d.c_tok_revealed;
  if(d.pin){try{localStorage.setItem('plantae_pin',d.pin)}catch(e){}
   var pe=$('pinBox');if(pe){pe.hidden=false;$('pinV').textContent=d.pin;$('apPw').textContent='Plantae-'+d.pin}}
  if($('ssid').value==='')$('ssid').value=d.ssid||'';
  $('pass').placeholder=d.has_pass?'Saved — leave blank to keep':'Wi-Fi password';
  $('keyState').textContent=d.cloud_configured?'A Supabase key is saved on this device.':'No Supabase key saved — readings stay on the device.';
  /* nodeCount used to be hard-coded to 2, so a third or fourth node
     configured on the device never appeared in any dropdown. It now comes
     from the device itself and the selectors rebuild when it changes. */
  syncNodeSelectors();
  var os=$('calOhms');
  if(os.options.length===0){OHMS.forEach(function(v){var o=document.createElement('option');o.value=v;o.textContent=ohm(v);os.appendChild(o)});os.value=10000}
 });
}

/* ---- calibration ---- */
function loadCal(){
 var n=$('calNode').value||0;
 get('/get_precision_cal?node='+n,function(d){
  var me=(d.nodes||[]).filter(function(x){return x.node==n})[0]||{};
  var pts=(d.points||[]).filter(function(p){return p.vpp_mv>0});
  var model=d.model||'none', rms=d.model_rms_pct;
  $('calState').innerHTML=
   '<table><tbody>'+
   row('Captured points',(me.count||0)+' of '+((d.points||[]).length||OHMS.length))+
   row('Curve ready',me.ready?'<span class="tag ok">yes</span>':'<span class="tag warn">no</span>')+
   row('Fitted model',model==='none'?'<span class="tag warn">not fitted</span>':'<span class="tag ok">'+esc(model)+'</span>')+
   row('Expected error',(rms!=null?(+rms).toFixed(2)+' %':'—'))+
   '</tbody></table>'+
   /* "curve ready: yes" beside "fitted model: -" reads like a contradiction.
      It is not: ready means the anchors are usable, while the model is only
      adopted if cross-validation says it beats plain interpolation. Say so. */
   (model==='none'&&(me.count||0)>0
     ? '<p class="note" style="margin-top:10px">Readings are resolving by '
       +((me.count||0)>=2?'interpolating between your captured anchors':'exact anchor match only')
       +'. A fitted curve was '+((me.count||0)<3?'not attempted &mdash; it needs at least three points'
                                              :'attempted but did not survive cross-validation, so it was rejected rather than trusted')
       +'. Capture more references &mdash; five or six spread across the decades &mdash; and the curve will lock in.</p>'
     : '');
  /* Show WHICH points the device is willing to use, and say plainly why the
     others were set aside. A farmer holding a resistor needs to know that the
     reading was rejected, not just that a number looks odd. */
  var used=pts.filter(function(p){return p.usable!==false});
  $('calRows').innerHTML=pts.length?pts.map(function(p){
   var ok=p.usable!==false;
   return '<tr><td>'+(ok?'':'<span class="tag warn">skipped</span> ')+ohm(p.ohms)+'</td>'+
          '<td'+(ok?'':' style="opacity:.55"')+'>'+(+p.vpp_mv).toFixed(4)+' mV</td></tr>';
  }).join(''):
   '<tr><td colspan="2" style="color:var(--ink3);text-align:center;padding:18px">No references captured yet.</td></tr>';

  var skipped=pts.length-used.length;
  var note='';
  if(skipped>0){
   note='<div class="msg on warn" style="margin-top:12px">'+
        '<b>'+skipped+' reference'+(skipped>1?'s were':' was')+' set aside.</b> '+
        'For a calibration to work, a bigger resistor must always give a bigger voltage. '+
        'These ones did not &mdash; a larger resistor read the same as, or less than, a smaller one. '+
        'That happens at the very bottom and very top of what this circuit can measure, where it '+
        'simply runs out of sensitivity. The device is ignoring them rather than guessing.'+
        '</div>';
  }
  if(d.range_min_ohm>0&&d.range_max_ohm>0&&used.length>=2){
   note+='<div class="msg on ok" style="margin-top:10px">'+
         '<b>This probe can reliably measure '+ohm(d.range_min_ohm)+' to '+ohm(d.range_max_ohm)+'.</b> '+
         'Readings inside that window are trustworthy. Outside it the device will say so '+
         'instead of inventing a number.</div>';
  }
  $('calNote').innerHTML=note;
 });
}
/* Turn a device error code into something a farmer can act on. */
function calAdvice(d){
 if(!d) return '';
 if(d.code==='indistinguishable')
  return 'Two different resistors are giving the device the same voltage, so it cannot tell '+
         'them apart. Use resistor values that are further apart &mdash; roughly 3x steps, '+
         'like 3.3 k, 10 k, 33 k, 100 k.';
 if(d.code==='non_monotonic')
  return 'A bigger resistor gave a smaller voltage, which cannot be right. Check that both '+
         'probe clips are gripping bare metal and that the resistor legs are clean, then try again.';
 if(d.hint) return d.hint;
 return '';
}
function capture(){
 var n=$('calNode').value, o=$('calOhms').value;
 $('calGo').disabled=true;msg('calMsg','Capturing '+ohm(o)+' on node '+(+n+1)+'… hold the probes still.','');
 post('/capture_precision_cal?node='+n+'&ohms='+o,function(d){
  $('calGo').disabled=false;
  msg('calMsg','Captured '+ohm(d.ohms)+' — '+(+d.vpp_mv).toFixed(4)+' mV, quality '+(+d.quality_pct).toFixed(0)+'%, spread '+(+d.spread_pct).toFixed(1)+'%.'+
   (d.model&&d.model!=='none'?' Model: '+d.model+' ±'+(+d.model_rms_pct).toFixed(2)+'%.':''),'ok');
  loadCal();
 },function(d){
  $('calGo').disabled=false;
  if(d&&d.hint){
   // Show the measurement, not just the refusal — the numbers say which way it failed.
   $('calMsg').className='msg on bad';
   $('calMsg').innerHTML='<b>'+esc(d.error)+'</b><br><br>'+esc(d.hint)+
    '<br><br><span class="num">signal '+(+d.vpp_mv).toFixed(3)+' mV · noise '+(+d.noise_mv).toFixed(3)+
    ' mV · '+(+d.noise_ratio_pct).toFixed(0)+' % of signal · '+d.good_observations+' of '+d.needed+' good repeats</span>';
  } else {
   var adv=calAdvice(d);
   if(d&&d.error&&adv){
    $('calMsg').className='msg on bad';
    $('calMsg').innerHTML='<b>'+esc(d.error)+'</b><br><br>'+adv;
   } else {
    msg('calMsg',(d&&d.error)?d.error:'Capture failed. Check the connection and try again.','bad');
   }
  }
 });
}
function clearCal(){
 if(!confirm('Clear all captured references for this node?'))return;
 post('/clear_precision_cal?node='+$('calNode').value,function(){msg('calMsg','Calibration cleared.','warn');loadCal()},
  function(){toast('Could not clear calibration.')});
}

/* ---- wifi ---- */
function scan(){
 $('scanBtn').disabled=true;$('scanBtn').textContent='Scanning…';
 get('/wifi_scan',function(d){
  $('scanBtn').disabled=false;$('scanBtn').textContent='Scan networks';
  var n=d.networks||[];
  $('scanList').innerHTML=n.length?n.map(function(w){
   return '<div class="net"><div><div class="n">'+esc(w.ssid)+'</div>'+
    '<div class="m">'+(w.secure?'secured':'open')+' · '+w.rssi+' dBm</div></div>'+
    '<button class="btn" onclick="pickNet(\''+esc(w.ssid).replace(/'/g,"\\'")+'\')">Use</button></div>'}).join(''):
   '<p class="note" style="padding:14px 0">No networks found.</p>';
 },function(){$('scanBtn').disabled=false;$('scanBtn').textContent='Scan networks';toast('Scan failed.')});
}
function pickNet(s){$('ssid').value=s;$('pass').focus()}
function connect(){
 var s=encodeURIComponent($('ssid').value), p=encodeURIComponent($('pass').value);
 msg('wifiMsg','Connecting to '+$('ssid').value+'… this page may briefly drop.','');
 post('/wifi_connect?ssid='+s+'&pass='+p,function(){
  // The handler replies the instant it calls WiFi.begin(), long before the
  // association and DHCP can finish, so its reply carries no "connected"
  // field and never did. Reading one here left the page stuck on the
  // pending message forever while the device was in fact connecting fine.
  // Poll the real status instead of trusting the request's own success.
  pollWifi(0);
 },function(){msg('wifiMsg','Could not reach the device — it may be switching networks. Reload in a moment.','warn')});
}
function wifiWhy(d){
 // Report WiFi.status() in words. "Waiting" forever is the least useful
 // thing the page can say when the radio already knows what went wrong.
 var c=d?d.status:-1;
 if(c===1)return ' — that network was not found. The ESP32-S3 is 2.4 GHz only, so a 5 GHz SSID never appears.';
 if(c===4)return ' — the access point rejected the password.';
 if(c===6)return ' — the access point disconnected us.';
 return '';
}
function pollWifi(tries){
 get('/wifi_status',function(d){
  if(d&&d.connected){msg('wifiMsg','Connected. IP '+(d.ip||'')+' · '+(d.rssi||0)+' dBm','ok');return}
  if(tries>=20){msg('wifiMsg','Not connected'+wifiWhy(d)+' The device will keep retrying every 10 s.','warn');return}
  setTimeout(function(){pollWifi(tries+1)},1500);
 },function(){
  // The AP drops briefly while the radio retunes to the router's channel.
  // That is expected mid-connect, so keep polling rather than calling it a
  // failure.
  if(tries>=20){msg('wifiMsg','Lost contact with the device. Reload the page.','warn');return}
  setTimeout(function(){pollWifi(tries+1)},1500);
 });
}
function saveKey(){
 var k=$('apikey').value.trim();
 if(!k){toast('Paste a key first.');return}
 post('/save_settings?sb_api_key='+encodeURIComponent(k),function(){
  $('apikey').value='';toast('Key saved. Upload enabled.');loadSettings();
 },function(){toast('Saved — the device is reconnecting.');setTimeout(loadSettings,3000)});
}
function esc(s){return String(s==null?'':s).replace(/[&<>"']/g,function(c){return{'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]})}

/* ---- crops ---- */
function assignedCrop(n){try{return localStorage.getItem('plantae.crop.'+n)||''}catch(e){return (window._crop||{})[n]||''}}
function setAssigned(n,id){try{localStorage.setItem('plantae.crop.'+n,id)}catch(e){window._crop=window._crop||{};window._crop[n]=id}}

function renderCrops(){
 var sel=$('cropNode');
 if(sel.options.length===0){for(var i=0;i<nodeCount;i++){var o=document.createElement('option');o.value=i;o.textContent='Node '+(i+1);sel.appendChild(o)}}
 var cc=$('cropCats');
 if(cc.children.length===0){
  var keys=['all'].concat(Object.keys(CATS));
  cc.innerHTML=keys.map(function(k){
   return '<button class="chip'+(k===cropFilter?' on':'')+'" onclick="setCat(\''+k+'\')">'+(k==='all'?'All':CATS[k])+'</button>'}).join('');
 }
 var q=($('cropQ').value||'').toLowerCase().trim();
 var node=+sel.value||0, cur=assignedCrop(node);
 var list=CROPS.filter(function(c){
  if(cropFilter!=='all'&&c.c!==cropFilter)return false;
  if(!q)return true;
  if((c.n+' '+c.s+' '+c.f).toLowerCase().indexOf(q)>=0)return true;
  return c.dis.some(function(d){return (d.n+' '+d.p).toLowerCase().indexOf(q)>=0});
 });
 var html=list.map(function(c){
  var th=STRESS[c.d]||STRESS.moderate;
  var mine=[]; for(var k=0;k<nodeCount;k++) if(assignedCrop(k)===c.id) mine.push(k+1);
  var on=mine.length>0;
  var btns=''; for(var k=0;k<nodeCount;k++){
   var isOn=assignedCrop(k)===c.id;
   btns+='<button class="btn'+(isOn?' p':'')+'" onclick="assign('+k+',\''+c.id+'\')">'+
         (isOn?'✓ Node '+(k+1):'Set Node '+(k+1))+'</button>';
  }
  return '<div class="crop'+(on?' assigned':'')+'" id="crop-'+c.id+'">'+
   '<div class="top"><div class="ico">'+c.e+'</div><div>'+
     '<h3>'+esc(c.n)+'</h3><div class="sci">'+esc(c.s)+'</div></div></div>'+
   '<div class="meta">'+
     '<span class="tag">'+(CATS[c.c]||c.c)+'</span>'+
     '<span class="tag">'+esc(c.f)+'</span>'+
     '<span class="tag'+(c.d==='high'?' warn':(c.d==='low'?' ok':''))+'">'+c.d+' drought risk</span>'+
     (on?'<span class="tag ok">Node '+mine.join(', ')+'</span>':'')+
   '</div>'+
   /* Where the old build printed a fabricated "healthy kΩ" band, this shows
      the thing that is actually measurable: how far THIS plant has drifted
      from its own baseline. */
   '<div class="zone"><div class="zl">Stress thresholds</div>'+
     '<div class="zv">mild +'+th.mild+'%  ·  severe +'+th.severe+'%</div>'+
     '<div class="zs">rise above this plant&rsquo;s own baseline</div></div>'+
   '<p class="note" style="margin-bottom:12px"><b>Water:</b> '+esc(c.w)+'</p>'+
   '<button class="dztoggle" onclick="toggleDz(\''+c.id+'\')" id="dzb-'+c.id+'">'+
     'Diseases &amp; early signs ('+c.dis.length+') &darr;</button>'+
   '<div id="dz-'+c.id+'" style="display:none">'+
    c.dis.map(function(d){
     return '<div class="dz"><h4>'+esc(d.n)+'</h4><div class="pth">'+esc(d.p)+'</div>'+
      '<p><b>Signs:</b> '+esc(d.sy)+'</p><p><b>Favoured by:</b> '+esc(d.fa)+'</p>'+
      '<div class="tl">Telemetry: '+esc(d.tel)+'</div></div>'}).join('')+
   '</div>'+
   '<div class="setrow">'+btns+'</div>'+
   '</div>';
 }).join('');
 $('cropList').innerHTML=list.length?('<div class="cropgrid">'+html+'</div>'):
   '<div class="card"><p class="note" style="text-align:center;padding:16px">No crops match that search.</p></div>';
}
function toggleDz(id){
 var d=$('dz-'+id), b=$('dzb-'+id);
 var open=d.style.display!=='none';
 d.style.display=open?'none':'block';
 b.innerHTML='Diseases &amp; early signs ('+d.querySelectorAll('.dz').length+') '+(open?'&darr;':'&uarr;');
}
function setCat(k){cropFilter=k;var b=$('cropCats').children;for(var i=0;i<b.length;i++)b[i].classList.remove('on');
 var keys=['all'].concat(Object.keys(CATS));b[keys.indexOf(k)].classList.add('on');renderCrops()}

function assign(node,id){
 var c=CROPS.filter(function(x){return x.id===id})[0];if(!c)return;
 setAssigned(node,id);
 // Push the crop name and species to the device so /live and the CSV export
 // label the node with what is actually growing on it.
 var cfg=[];
 for(var i=0;i<nodeCount;i++){
  var cid=assignedCrop(i), cc=CROPS.filter(function(x){return x.id===cid})[0];
  cfg.push({id:i,name:cc?cc.n:('Node '+(i+1)),variety:cc?cc.s:'Unassigned',
            min:800,max:130000});
 }
 var x=new XMLHttpRequest();x.open('POST','/save_nodes',true);pinHdr(x);
 x.setRequestHeader('Content-Type','application/json');
 x.onload=function(){toast(c.n+' assigned to node '+(node+1)+'.')};
 x.onerror=function(){toast('Saved locally; device did not confirm.')};
 x.send(JSON.stringify(cfg));
 renderCrops();
}

/* ---- front-end signal check ---- */
function diag(){
 var n=$('calNode').value||0;
 $('diagGo').disabled=true;$('diagGo').textContent='Measuring…';
 $('diagOut').innerHTML='<p class="note">Driving node '+(+n+1)+'… about 2 seconds.</p>';
 get('/diag?node='+n,function(d){
  $('diagGo').disabled=false;$('diagGo').textContent='Run signal check';
  /* drive_ok alone was the old test, and it passed while nothing was
     coming out. Require observed output too. */
  var good=d.drive_ok!==false&&(d.drive_observed===false||d.drive_output_ok!==false)&&d.responds&&d.noise_ratio_pct<=20;
  $('diagOut').innerHTML=
   '<div class="msg on '+(good?'ok':'bad')+'">'+esc(d.verdict)+'</div>'+
   '<table><tbody>'+
   row('Excitation OFF',(d.offset_mv!=null?(+d.offset_mv).toFixed(4)+' mV':'—'))+
   row('Excitation ON',(d.driven_vpp_mv!=null?'<b>'+(+d.driven_vpp_mv).toFixed(4)+' mV</b>':'—'))+
   row('Noise',(+d.noise_mv).toFixed(4)+' mV ('+(+d.noise_ratio_pct).toFixed(0)+' % of signal)')+
   row('Responds to drive',d.responds?'<span class="tag ok">yes</span>':'<span class="tag bad">no</span>')+
   row('PGA gain index',d.gain_index)+
   row('Clipping',d.saturated?'<span class="tag bad">yes</span>':'no')+
   /* "Configured" is not "producing". drive_ok read `running` for hours while
      the excitation was dead, so the amplitude that actually came back is
      shown on the same row and cannot be mistaken for it. */
   row('Excitation generator',d.drive_ok
       ?'<span class="tag ok">configured</span> '+d.drive_freq_hz+' Hz · '+d.drive_res_bits+'-bit'
       :'<span class="tag bad">did not start</span>')+
   row('Excitation output',(d.drive_observed===false)
       ?'<span class="tag">not observed</span> no calibrated node has reported yet'
       :(d.drive_last_vpp_mv!=null&&d.drive_output_ok!=null)
       ?((d.drive_output_ok?'<span class="tag ok">present</span> ':'<span class="tag bad">none detected</span> ')
         +(+d.drive_last_vpp_mv).toFixed(1)+' mV last cycle')
       :'—')+
   row('Drive re-attachments',(d.drive_reattachments!=null
       ?d.drive_reattachments+(d.drive_reject_streak?' · '+d.drive_reject_streak+' rejected in a row':'')
       :'—'))+
   row('Waited for hardware',(d.wait_ms!=null?d.wait_ms+' ms':'—'))+
   '</tbody></table>';
 },function(why){
  $('diagGo').disabled=false;$('diagGo').textContent='Run signal check';
  $('diagOut').innerHTML='<div class="msg on bad">Signal check did not run &mdash; '+esc(String(why))+'</div>';
 },25000);
}


/* ---- ground-truth labelling ---- */
function saveObservation(){
 var n=$('obsNode').value||0, l=$('obsLabel').value,
     sv=$('obsSev').value, note=$('obsNote').value||'';
 var q='/observe?node='+encodeURIComponent(n)+'&label='+encodeURIComponent(l)+
       '&note='+encodeURIComponent(note)+(sv!==''?'&severity='+encodeURIComponent(sv):'');
 get(q,function(d){
  msg('obsMsg','Recorded. '+(d.clock
      ? 'It will upload with the next sync.'
      : 'The clock is not set yet, so it is stored without a timestamp and will be '+
        'stamped on upload.')+' '+d.queued+' waiting to send.','ok');
  $('obsNote').value='';
 },function(why){ msg('obsMsg',String(why),'bad'); });
}

/* ---- manual configuration ---- */

/* Measurement speed presets.
   Speed is the live integration window and nothing else, so one control is
   enough. The figures are what this instrument actually did on a 10 k
   reference over two interleaved rounds -- not a datasheet claim -- and they
   quote the scatter of the RAW resistance, the value that gets logged,
   uploaded and scored, rather than the smoothed number on screen. */
/* Every preset here integrates a whole number of excitation cycles AND a whole
   number of both 50 and 60 Hz cycles, so mains hum cancels instead of leaking
   through with a random phase. 333 ms used to sit in this list, labelled
   Precise and recommended for calibration — it is coherent with nothing
   (9.99 / 16.65 / 19.98 cycles). Any custom window is snapped to this grid. */
var SPEED_PRESETS={
 '100':'Fast — about 2.8 readings per second. 3 excitation cycles, 5 of 50 Hz, '+
       '6 of 60 Hz. Use it while positioning probes, where you want the number to react.',
 '200':'Balanced — about 1.9 readings per second. 6 / 10 / 12 cycles. The default.',
 '300':'Precise — about 1.3 readings per second. 9 excitation cycles, 15 of 50 Hz, '+
       '18 of 60 Hz: the longest fully coherent window before the refresh gets slow. '+
       'Best for calibration, overnight logging and demonstrations.'
};
function speedHint(){
 var s=$('cfgSpeed'), h=$('cfgSpeedHint');
 if(!s||!h) return;
 h.innerHTML=esc(SPEED_PRESETS[s.value]||
   'Custom window — set it in "Live window" below. Each reading averages whole '+
   'excitation cycles, so noise falls roughly as the square root of the window.');
}
/* Choosing a preset applies it immediately -- a speed control that needs a
   second click to take effect is not a speed control. It goes through
   saveConfig so there is only one path to the device, but only once
   loadConfig has filled the other fields: firing early would post empty
   strings for frequency and the thermistor constants and be rejected. */
function applySpeed(){
 var s=$('cfgSpeed');
 if(s&&s.value&&$('cfgWin')) $('cfgWin').value=s.value;
 speedHint();
 if($('cfgFreq')&&$('cfgFreq').value!=='') saveConfig();
}
/* Typing a window by hand must not leave the dropdown asserting a speed the
   device is not running. */
function syncSpeed(){
 var w=$('cfgWin'), s=$('cfgSpeed');
 if(!w||!s) return;
 s.value=SPEED_PRESETS[String(w.value)]?String(w.value):'';
 speedHint();
}

function loadConfig(){
 get('/config',function(d){
  if($('cfgFreq')) $('cfgFreq').value=d.freq_hz;
  if($('cfgWin'))  $('cfgWin').value=d.window_ms;
  syncSpeed();
  if($('cfgPrec')) $('cfgPrec').value=d.precise_ms;
  if($('cfgDwell'))$('cfgDwell').value=d.dwell;
  if($('cfgSnap')) $('cfgSnap').value=(d.anchor_snap?'1':'0');
  if($('cfgSweep'))$('cfgSweep').value=d.sweep_min;
  if($('cfgTz'))   $('cfgTz').value=d.tz_min;
  if($('cfgBeta'))  $('cfgBeta').value=d.ntc_beta;
  if($('cfgR0'))    $('cfgR0').value=d.ntc_r0;
  if($('cfgSeries'))$('cfgSeries').value=d.ntc_series;
  if($('cfgTcoef')) $('cfgTcoef').value=d.temp_coeff;
  if($('cfgRefOhms')) $('cfgRefOhms').value=d.ref_ohms;
  if($('cfgRefNode')){
   /* Only ACTIVE nodes are offered: the acquisition loop cycles
      0..numActivePlants-1, so a reference parked beyond that would never be
      measured and the gain would sit at 1 forever while claiming to correct. */
   var sel=$('cfgRefNode'), cur=(d.ref_node==null?-1:d.ref_node);
   var h='<option value="-1">None — correction off</option>';
   for(var i=0;i<nodeCount;i++) h+='<option value="'+i+'">Node '+(i+1)+'</option>';
   sel.innerHTML=h;
   sel.value=(cur>=0&&cur<nodeCount)?String(cur):'-1';
  }
  if($('driftRows')){
   var st;
   if(d.ref_node==null||d.ref_node<0) st='<span class="tag">off — no reference node</span>';
   else if(!(d.ref_base_vpp>0))       st='<span class="tag warn">no baseline — press "Set baseline now"</span>';
   else if(!d.drift_window_ok)        st='<span class="tag bad">baseline was taken at '+
        (d.ref_base_window_ms||0)+' ms but the speed is now '+d.window_ms+
        ' ms — correction is OFF until you re-baseline</span>';
   else if(d.drift_rejected)          st='<span class="tag bad">last ratio refused — check the reference is connected</span>';
   else st='<span class="tag ok">correcting</span>';
   $('driftRows').innerHTML=
    row('Status',st)+
    row('Baseline',(d.ref_base_vpp>0
        ?(+d.ref_base_vpp).toFixed(3)+' mV at '+(d.ref_base_window_ms||0)+' ms'
        :'&mdash;'))+
    row('Correction now',(d.drift_active
        ?(((+d.drift_pct)>=0?'+':'')+(+d.drift_pct).toFixed(2)+' % &nbsp;(gain '+(+d.drift_gain).toFixed(5)+')')
        :'&mdash;'))+
    row('Reference readings',String(d.drift_updates||0));
  }
  if($('cfgTempRows')) $('cfgTempRows').innerHTML=
    row('Thermistor',(d.ntc_ohm!=null?(+d.ntc_ohm).toFixed(0)+' Ω':'<span class="tag warn">not fitted</span>'))+
    row('Temperature',(d.temperature_c!=null?(+d.temperature_c).toFixed(2)+' °C':'—'))+
    row('Source',esc(d.temperature_source||'none'));
 });
}
function saveConfig(){
 var q='/config?freq='+encodeURIComponent($('cfgFreq').value)+
       '&window='+encodeURIComponent($('cfgWin').value)+
       '&precise='+encodeURIComponent($('cfgPrec').value)+
       '&dwell='+encodeURIComponent($('cfgDwell').value)+
       ($('cfgSnap')?'&anchor_snap='+encodeURIComponent($('cfgSnap').value):'')+
       '&sweep_min='+encodeURIComponent($('cfgSweep').value)+
       ($('cfgTz')&&$('cfgTz').value!==''?'&tz_min='+encodeURIComponent($('cfgTz').value):'')+
       '&ntc_beta='+encodeURIComponent($('cfgBeta').value)+
       '&ntc_r0='+encodeURIComponent($('cfgR0').value)+
       '&ntc_series='+encodeURIComponent($('cfgSeries').value)+
       '&temp_coeff='+encodeURIComponent($('cfgTcoef').value)+
       ($('cfgRefNode')?'&ref_node='+encodeURIComponent($('cfgRefNode').value):'')+
       ($('cfgRefOhms')&&$('cfgRefOhms').value!==''?'&ref_ohms='+encodeURIComponent($('cfgRefOhms').value):'');
 get(q,function(d){
  // Echo back what the DEVICE accepted, not what was typed: the handler
  // clamps out-of-range values, and the dropdown must follow the hardware.
  if($('cfgWin')) $('cfgWin').value=d.window_ms;
  syncSpeed();
  msg('cfgMsg','Saved. Excitation '+d.freq_hz+' Hz, live window '+d.window_ms+
      ' ms, precise '+d.precise_ms+' ms, '+d.dwell+' readings per node, sweep every '+
      d.sweep_min+' min.','ok');
  loadCal();
 },function(why){ msg('cfgMsg',String(why),'bad'); });
}

/* ---- membrane capacitance: fixture characterisation ---- */
function fxNum(v,d,suf){ return (v==null)?'&mdash;':((+v).toFixed(d)+(suf||'')); }
function loadFixture(){
 get('/trim',trimShow);
 var n=$('fxNode')?($('fxNode').value||0):0;
 get('/fixture_status?node='+encodeURIComponent(n),function(d){
  var st;
  if(d.solved)         st='<span class="tag ok">'+d.points+' references &mdash; trustworthy from '+
                          ohm(d.span_min)+' to '+ohm(d.span_max)+'</span>';
  else if(d.points===1)st='<span class="tag warn">1 reference &mdash; capture at least one more</span>';
  else                 st='<span class="tag warn">not characterised &mdash; capture a known resistor</span>';
  /* Agreement between the magnitude and phase estimates is the honest
     confidence signal, so it is shown as a verdict rather than a number. */
  var ag=d.agree_pct, agTxt;
  if(ag==null) agTxt='&mdash;';
  else if(ag<15) agTxt='<span class="tag ok">'+(+ag).toFixed(1)+' % apart &mdash; consistent</span>';
  else if(ag<40) agTxt='<span class="tag warn">'+(+ag).toFixed(1)+' % apart &mdash; weak</span>';
  else           agTxt='<span class="tag bad">'+(+ag).toFixed(1)+' % apart &mdash; do not report this</span>';
  var r2=d.fit_r2, r2Txt;
  if(r2==null) r2Txt='&mdash;';
  else if(r2>=0.9) r2Txt='<span class="tag ok">'+(+r2).toFixed(3)+'</span>';
  else             r2Txt='<span class="tag bad">'+(+r2).toFixed(3)+' &mdash; the model does not fit</span>';
  var refs=(d.refs||[]).map(function(v){return ohm(v)}).join(', ')||'&mdash;';
  if($('fxRows')) $('fxRows').innerHTML=
    row('Fixture',st)+
    row('References',refs+' <span class="note">('+d.points+' of '+d.max_points+')</span>')+
    row('Membrane C (magnitude)',d.cm_nf==null?'&mdash;':(+d.cm_nf).toFixed(3)+' nF')+
    row('Membrane C (phase)',d.cm_phase_nf==null?'&mdash;':(+d.cm_phase_nf).toFixed(3)+' nF')+
    row('Agreement',agTxt)+
    row('Fit R²',r2Txt)+
    row('Tissue R',d.tissue_r==null?'&mdash;':ohm(d.tissue_r))+
    row('Sweep frequencies',(d.freqs||[]).join(', ')+' Hz')+
    row('Last sweep',d.sweep_age_ms?Math.round(d.sweep_age_ms/1000)+' s ago':'never');
 },function(why){ msg('fxMsg',String(why),'bad'); });
}
function fixtureCapture(){
 var n=$('fxNode')?($('fxNode').value||0):0, o=$('fxOhms')?$('fxOhms').value:'';
 if(!o){ msg('fxMsg','Enter the value of the resistor that is connected right now.','warn'); return; }
 msg('fxMsg','Sweeping five frequencies, five repeats each — about 36 seconds…','');
 get('/fixture_capture?node='+encodeURIComponent(n)+'&ohms='+encodeURIComponent(o),
  function(d){
   msg('fxMsg','Stored '+ohm(d.ohms)+'. The fixture now holds '+d.points+' reference'+
       (d.points===1?'':'s')+
       (d.solved?', trustworthy from '+ohm(d.span_min)+' to '+ohm(d.span_max)+'.'
                :' — capture at least one more.'),'ok');
   loadFixture();
  },function(why){ msg('fxMsg',String(why),'bad'); });
}
function fixtureClear(){
 var n=$('fxNode')?($('fxNode').value||0):0;
 get('/fixture_capture?node='+encodeURIComponent(n)+'&clear=1',function(){
  msg('fxMsg','All references cleared for this node.','warn'); loadFixture();
 },function(why){ msg('fxMsg',String(why),'bad'); });
}
function sweepNow(){
 var n=$('fxNode')?($('fxNode').value||0):0;
 msg('fxMsg','Measuring across five frequencies…','');
 get('/sweep_now?node='+encodeURIComponent(n),function(d){
  if(d.cm_nf==null) msg('fxMsg','The sweep ran but no capacitance could be extracted — check the fit R² below.','warn');
  else msg('fxMsg','Membrane capacitance '+(+d.cm_nf).toFixed(3)+' nF, tissue R '+
       (d.tissue_r==null?'—':ohm(d.tissue_r))+'.','ok');
  loadFixture();
 },function(why){ msg('fxMsg',String(why),'bad'); });
}

/* Capture the reference channel's Vpp as the gain baseline. Takes a few
   seconds: it uses the precise window and seven repeats, because everything
   the correction does afterwards is measured against this one number. */
function learnBaseline(){
 if($('cfgRefNode')&&$('cfgRefNode').value==='-1'){
  msg('driftMsg','Select a reference node and press "Save reference" first.','warn'); return;
 }
 msg('driftMsg','Measuring the reference — this takes a few seconds…','');
 get('/drift_baseline',function(d){
  msg('driftMsg','Baseline set: '+(+d.base_vpp).toFixed(3)+' mV on node '+(d.node+1)+
      ' from '+d.samples+' readings, spread '+(+d.spread_pct).toFixed(2)+' %. '+
      'Readings are now held to this point.','ok');
  loadConfig();
 },function(why){ msg('driftMsg',String(why),'bad'); });
}

/* ---- keyboard shortcuts ----------------------------------------------
   Typing in a field must never trigger one, so every handler bails out
   when the focus is inside an input or select. */
var VIEW_KEYS={'1':'pair','2':'live','3':'crops','4':'cal','5':'wifi','6':'sys'};
document.addEventListener('keydown',function(e){
 var t=e.target||{}, tag=(t.tagName||'').toLowerCase();
 if(tag==='input'||tag==='select'||tag==='textarea'||t.isContentEditable) return;
 if(e.ctrlKey||e.metaKey||e.altKey) return;

 if(VIEW_KEYS[e.key]){ go(VIEW_KEYS[e.key]); e.preventDefault(); return; }
 var k=e.key.toLowerCase();
 if(k==='r'){ tick(); toast('Refreshed'); e.preventDefault(); return; }
 if(k==='d'&&typeof diag==='function'){ go('cal'); diag(); e.preventDefault(); return; }
 if(k==='c'&&typeof capture==='function'){ go('cal'); capture(); e.preventDefault(); return; }
 if(k==='?'||(k==='/'&&e.shiftKey)){ showShortcuts(); e.preventDefault(); return; }
 if(k==='escape'){ var o=$('shortcutSheet'); if(o) o.remove(); }
});
function showShortcuts(){
 var old=$('shortcutSheet'); if(old){ old.remove(); return; }
 var d=document.createElement('div');
 d.id='shortcutSheet';
 d.style.cssText='position:fixed;inset:0;background:rgba(15,23,42,.45);display:grid;place-items:center;z-index:9998';
 d.innerHTML='<div class="card" style="max-width:380px;margin:0">'+
  '<div class="eyebrow">Keyboard shortcuts</div><table><tbody>'+
  row('1 &hellip; 6','Switch tab')+
  row('R','Refresh readings')+
  row('D','Run signal check')+
  row('C','Capture calibration point')+
  row('?','This list')+
  row('Esc','Close')+
  '</tbody></table></div>';
 d.onclick=function(){ d.remove(); };
 document.body.appendChild(d);
}

/* ---- system ---- */
function loadSys(){
 get('/journal',function(d){
  var pct=Math.min(100,+d.fill_pct||0);
  $('jBar').style.width=pct+'%';
  $('jRows').innerHTML=
   row('Stored readings',(d.records_total||0).toLocaleString())+
   row('Waiting to upload','<b>'+(d.records_pending||0).toLocaleString()+'</b>')+
   row('Dropped (storage full)',(d.records_dropped||0).toLocaleString())+
   row('Flash used',pct.toFixed(1)+' % of '+Math.round((d.capacity_bytes||0)/1024)+' KB')+
   row('Upload',d.online?(d.cloud_configured?'<span class="tag ok">enabled</span>':'<span class="tag warn">no key</span>'):'<span class="tag">offline</span>');
 });
 get('/wifi_status',function(d){
  $('netTxt').textContent=d.connected?(d.ssid||'online'):'offline';
  $('sysRows').innerHTML=
   row('Wi-Fi',d.connected?esc(d.ssid)+' · '+d.rssi+' dBm':'not connected')+
   row('IP address',d.ip||'—')+
   row('Access point',d.ap_ip||'—')+
   row('Clock',d.network_time_valid?'synchronised':'not set')+
   row('Cloud transport',d.transport||'—')+
   row('Uploads',(d.telemetry_successes||0)+' of '+(d.telemetry_attempts||0))+
   row('Last error',d.cloud_error?esc(d.cloud_error).slice(0,60):'none');
 });
}
function wipeLog(){
 if(!confirm('Delete the stored CSV log? Readings already uploaded are unaffected.'))return;
 post('/clear_flash_log',function(){toast('Log cleared.');loadSys()},function(){toast('Could not clear the log.')});
}

loadSettings();tick();loadSys();renderCrops();loadConfig();
setInterval(tick,450);
setInterval(function(){if($('v-sys').classList.contains('on'))loadSys()},6000);
</script>
</body>
</html>
)rawliteral";

// -------------------------------------------------------------
// Wi-Fi / Supabase Utility Helpers
// -------------------------------------------------------------
// -------------------------------------------------------------
// Local HTTP API headers
//
// Every endpoint previously sent Access-Control-Allow-Origin: *, which let
// ANY web page the farmer happened to have open read this device's API while
// their machine was on the same network -- including /get_settings, which
// returns the Supabase pairing token. The built-in dashboard is served from
// this same origin and therefore needs no CORS header at all.
//
// If you later host the dashboard somewhere else and genuinely need
// cross-origin access, add that one specific origin here rather than "*".
// -------------------------------------------------------------
void sendLocalApiHeaders() {
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("X-Content-Type-Options", "nosniff");
  server.sendHeader("Referrer-Policy", "no-referrer");
}

// "SEC-1A2B...9F0E" -- enough for the farmer to confirm which device they are
// looking at, useless to anyone trying to forge telemetry with it.
String maskedCloudToken() {
  const String t(cloudToken);
  if (t.length() < 12) return String("SEC-********");
  return t.substring(0, 8) + "..." + t.substring(t.length() - 4);
}

// True when the peer is on this device's own SoftAP subnet (192.168.4.x).
// Reaching that subnet requires having joined the AP, which requires the AP
// password, so it is a meaningful (if modest) trust boundary for pairing.
bool requestIsFromSoftAP() {
  const IPAddress peer = server.client().remoteIP();
  const IPAddress apIp = WiFi.softAPIP();
  return peer[0] == apIp[0] && peer[1] == apIp[1] && peer[2] == apIp[2];
}

// Device PIN. Until 20 Nov 2026 every local endpoint was open to anyone on
// the same Wi-Fi: at a venue that is everyone, and they could clear the
// calibration, change Wi-Fi, run the pump or (OTA had no password) flash new
// firmware. Now a 6-digit PIN, made once from the hardware RNG and kept in
// NVS, guards every action that changes something, the OTA upload, and the
// device's own access point (password "Plantae-<PIN>").
// Clients on that access point are trusted without the PIN: reaching it
// already needed the PIN. Reading values stays open on the LAN.
bool nvsLock(uint32_t waitMs);   // defined below
void nvsUnlock();
String adminPin = "";
String apPassword = "";
void loadOrCreateAdminPin() {
  if (nvsLock(400)) {
    prefs.begin("plantae_sys", false);
    adminPin = prefs.getString("pin", "");
    if (adminPin.length() != 6) {
      char b[8];
      snprintf(b, sizeof(b), "%06lu", (unsigned long)(esp_random() % 1000000UL));
      adminPin = b;
      prefs.putString("pin", adminPin);
    }
    prefs.end();
    nvsUnlock();
  }
  if (adminPin.length() != 6) adminPin = "000000";   // NVS failed: still not open
  apPassword = String("Plantae-") + adminPin;
}
static bool pinMatches(const String& given) {
  if (given.length() != adminPin.length() || adminPin.length() == 0) return false;
  uint8_t diff = 0;                                   // constant time
  for (size_t i = 0; i < given.length(); ++i) diff |= (uint8_t)(given[i] ^ adminPin[i]);
  return diff == 0;
}
bool pinGateOk() {
  if (requestIsFromSoftAP()) return true;
  // Header only: a custom header forces a CORS preflight, which this server
  // never grants, so a web page on another site cannot send it from your browser.
  return pinMatches(server.header("X-Plantae-Pin"));
}
void sendPinRequired() {
  server.sendHeader("Cache-Control", "no-store");
  server.send(401, "application/json",
              "{\"ok\":false,\"pin_required\":true,\"error\":\"Enter the device PIN to change settings.\"}");
}

// -------------------------------------------------------------
// NVS serialization
//
// Preferences is not thread-safe and this sketch touches it from two cores.
// nvsLock() blocks for up to `waitMs`; a false return means the caller must
// skip the write rather than proceed unguarded.
// -------------------------------------------------------------
// Ask the measurement task to release the hardware, then take it. Always pair
// with hwRelease().
// The waiter count is touched from the web-server task and read from the
// acquisition task on the other core, so read-modify-write has to be atomic.
// A bare volatile ++ is neither atomic nor, since C++20, even legal.
static portMUX_TYPE hwCountMux = portMUX_INITIALIZER_UNLOCKED;

static void hwWaiterAdd(int delta) {
  portENTER_CRITICAL(&hwCountMux);
  int n = (int)hwWaiters + delta;
  if (n < 0) n = 0;
  hwWaiters = (uint8_t)n;
  hwYieldRequested = (n > 0);
  portEXIT_CRITICAL(&hwCountMux);
}

bool hwAcquire(uint32_t waitMs) {
  const uint32_t t0 = millis();
  hwWaiterAdd(+1);
  const bool got = !hwMutex || (xSemaphoreTake(hwMutex, pdMS_TO_TICKS(waitMs)) == pdTRUE);
  hwLastAcquireWaitMs = millis() - t0;
  if (!got) hwWaiterAdd(-1);
  else      hwHeldSinceMs = millis();
  return got;
}

// A note on why this is a plain blocking take again.
//
// It was briefly rewritten to wait in 200 ms slices calling esp_task_wdt_reset()
// between them, to stop an 8 s wait in an HTTP handler starving the task
// watchdog. That put a watchdog call on EVERY caller -- including the
// measurement task, which calls hwAcquire(300) once per cycle at line ~10029
// and is not subscribed to the TWDT. The device then reboot-looped every
// 30-50 s with reason "task_watchdog", never completing a single measurement
// (seq stuck at 0), and a power cycle did not clear it.
//
// The right fix for the original problem is not to feed the watchdog from
// arbitrary tasks, it is to not block loopTask past the watchdog period at
// all: the web handlers below now wait 3 s, comfortably under it, and return
// a clean "busy, try again" instead.
//
// The serial-console handlers still wait 15-60 s on this same mutex. They are
// reachable: the bench console on the CH343 port was used throughout 28-30 Sep
// 2026, and a full 15 s wait there returned "hardware busy" without a reset.

void hwRelease() {
  hwWaiterAdd(-1);
  hwHandoffCount = hwHandoffCount + 1;   // volatile: no compound increment
  hwHeldSinceMs = 0;
  if (hwMutex) xSemaphoreGive(hwMutex);
}

// Cooperative wait that a long-running measurement stage can call to notice a
// waiting web handler. Returns true if the caller should abandon its cycle.
static inline bool hwSleepInterruptible(uint32_t ms) {
  const uint32_t deadline = millis() + ms;
  while ((int32_t)(deadline - millis()) > 0) {
    if (hwYieldRequested) return true;
    const uint32_t remain = deadline - millis();
    vTaskDelay(pdMS_TO_TICKS(remain > 25 ? 25 : remain));
  }
  return hwYieldRequested;
}

bool nvsLock(uint32_t waitMs = 400) {
  if (!nvsMutex) return true;   // pre-setup use is single-threaded
  return xSemaphoreTake(nvsMutex, pdMS_TO_TICKS(waitMs)) == pdTRUE;
}

void nvsUnlock() {
  if (nvsMutex) xSemaphoreGive(nvsMutex);
}

String jsonEscape(const String& input) {
  String out;
  out.reserve(input.length() + 8);
  for (size_t i = 0; i < input.length(); i++) {
    char c = input[i];
    switch (c) {
      case '\\': out += "\\\\"; break;
      case '"':  out += "\\\""; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if ((uint8_t)c < 0x20) out += ' ';
        else out += c;
    }
  }
  return out;
}


String resetReasonToString(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "power_on";
    case ESP_RST_EXT: return "external";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "interrupt_watchdog";
    case ESP_RST_TASK_WDT: return "task_watchdog";
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep_sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "sdio";
    default: return "unknown";
  }
}


bool supabaseConfigured() {
  String key = String(supabaseApiKey);
  return key.length() > 20 && !key.startsWith("REPLACE_");
}

// Set this to 1 only for a temporary transport diagnostic.
// Production firmware should leave it 0 so server certificate validation stays on.
#define PLANTAE_ALLOW_INSECURE_TLS 0

// GTS Root R1. Verified SHA-256: 2A:57:54:71:E3:13:40:BC:21:58:1C:BD:2C:F1:3E:15:84:63:20:3E:CE:94:BC:F9:D3:CC:19:6B:F0:9A:54:72
// Trust anchors for the Supabase TLS handshake.
//
// These were captured from the LIVE wire chain, not guessed. The server
// presents four certificates:
//
//   [0] CN=supabase.co          issued by WE1
//   [1] CN=WE1 (Google Trust)   issued by GTS Root R4
//   [2] CN=GTS Root R4          cross-signed by GlobalSign Root CA
//   [3] CN=GlobalSign Root CA   self-signed RSA  <-- the real anchor
//
// The original firmware trusted only "GTS Root R1", which signs a different
// (RSA) hierarchy entirely, so verification failed on every single request:
// HTTPClient returned -1 before any HTTP exchange and the cloud path was
// completely dead -- 0 successes out of every attempt ever made.
//
// Both GTS Root R4 and GlobalSign Root CA are included so verification still
// succeeds whether or not the edge keeps sending the cross-signed path, and
// ISRG Root X1 is here so a rotation to Let's Encrypt does not brick devices
// already deployed in the field.
static const char SUPABASE_TRUSTED_ROOTS[] PROGMEM = R"PEM(
/* GTS Root R4 (cross-signed, direct issuer of WE1) */
-----BEGIN CERTIFICATE-----
MIIDejCCAmKgAwIBAgIQf+UwvzMTQ77dghYQST2KGzANBgkqhkiG9w0BAQsFADBXMQswCQYDVQQG
EwJCRTEZMBcGA1UEChMQR2xvYmFsU2lnbiBudi1zYTEQMA4GA1UECxMHUm9vdCBDQTEbMBkGA1UE
AxMSR2xvYmFsU2lnbiBSb290IENBMB4XDTIzMTExNTAzNDMyMVoXDTI4MDEyODAwMDA0MlowRzEL
MAkGA1UEBhMCVVMxIjAgBgNVBAoTGUdvb2dsZSBUcnVzdCBTZXJ2aWNlcyBMTEMxFDASBgNVBAMT
C0dUUyBSb290IFI0MHYwEAYHKoZIzj0CAQYFK4EEACIDYgAE83Rzp2iLYK5DuDXFgTB7S0md+8Fh
zubeRr1r1WEYNa5A3XP3iZEwWus87oV8okB2O6nGuEfYKueSkWpz6bFyOZ8pn6KY019eWIZlD6GE
ZQbR3IvJx3PIjGov5cSr0R2Ko4H/MIH8MA4GA1UdDwEB/wQEAwIBhjAdBgNVHSUEFjAUBggrBgEF
BQcDAQYIKwYBBQUHAwIwDwYDVR0TAQH/BAUwAwEB/zAdBgNVHQ4EFgQUgEzW63T/STaj1dj8tT7F
avCUHYwwHwYDVR0jBBgwFoAUYHtmGkUNl8qJUC99BM00qP/8/UswNgYIKwYBBQUHAQEEKjAoMCYG
CCsGAQUFBzAChhpodHRwOi8vaS5wa2kuZ29vZy9nc3IxLmNydDAtBgNVHR8EJjAkMCKgIKAehhxo
dHRwOi8vYy5wa2kuZ29vZy9yL2dzcjEuY3JsMBMGA1UdIAQMMAowCAYGZ4EMAQIBMA0GCSqGSIb3
DQEBCwUAA4IBAQAYQrsPBtYDh5bjP2OBDwmkoWhIDDkic574y04tfzHpn+cJodI2D4SseesQ6bDr
arZ7C30ddLibZatoKiws3UL9xnELz4ct92vID24FfVbiI1hY+SW6FoVHkNeWIP0GCbaM4C6uVdF5
dTUsMVs/ZbzNnIdCp5Gxmx5ejvEau8otR/CskGN+hr/W5GvT1tMBjgWKZ1i4//emhA1JG1BbPzoL
JQvyEotc03lXjTaCzv8mEbep8RqZ7a2CPsgRbuvTPBwcOMBBmuFeU88+FSBX6+7iP0il8b4Z0QFq
IwwMHfs/L6K1vepuoxtGzi4CZ68zJpiq1UvSqTbFJjtbD4seiMHl
-----END CERTIFICATE-----
/* GlobalSign Root CA (terminating anchor of the Supabase chain) */
-----BEGIN CERTIFICATE-----
MIIDdTCCAl2gAwIBAgILBAAAAAABFUtaw5QwDQYJKoZIhvcNAQEFBQAwVzELMAkGA1UEBhMCQkUx
GTAXBgNVBAoTEEdsb2JhbFNpZ24gbnYtc2ExEDAOBgNVBAsTB1Jvb3QgQ0ExGzAZBgNVBAMTEkds
b2JhbFNpZ24gUm9vdCBDQTAeFw05ODA5MDExMjAwMDBaFw0yODAxMjgxMjAwMDBaMFcxCzAJBgNV
BAYTAkJFMRkwFwYDVQQKExBHbG9iYWxTaWduIG52LXNhMRAwDgYDVQQLEwdSb290IENBMRswGQYD
VQQDExJHbG9iYWxTaWduIFJvb3QgQ0EwggEiMA0GCSqGSIb3DQEBAQUAA4IBDwAwggEKAoIBAQDa
DuaZjc6j40+Kfvvxi4Mla+pIH/EqsLmVEQS98GPR4mdmzxzdzxtIK+6NiY6arymAZavpxy0Sy6sc
THAHoT0KMM0VjU/43dSMUBUc71DuxC73/OlS8pF94G3VNTCOXkNz8kHp1Wrjsok6Vjk4bwY8iGlb
Kk3Fp1S4bInMm/k8yuX9ifUSPJJ4ltbcdG6TRGHRjcdGsnUOhugZitVtbNV4FpWi6cgKOOvyJBNP
c1STE4U6G7weNLWLBYy5d4ux2x8gkasJU26Qzns3dLlwR5EiUWMWea6xrkEmCMgZK9FGqkjWZCrX
gzT/LCrBbBlDSgeF59N89iFo7+ryUp9/k5DPAgMBAAGjQjBAMA4GA1UdDwEB/wQEAwIBBjAPBgNV
HRMBAf8EBTADAQH/MB0GA1UdDgQWBBRge2YaRQ2XyolQL30EzTSo//z9SzANBgkqhkiG9w0BAQUF
AAOCAQEA1nPnfE920I2/7LqivjTFKDK1fPxsnCwrvQmeU79rXqoRSLblCKOzyj1hTdNGCbM+w6Dj
Y1Ub8rrvrTnhQ7k4o+YviiY776BQVvnGCv04zcQLcFGUl5gE38NflNUVyRRBnMRddWQVDf9VMOyG
j/8N7yy5Y0b2qvzfvGn9LhJIZJrglfCm7ymPAbEVtQwdpf5pLGkkeB6zpxxxYu7KyJesF12KwvhH
hm4qxFYxldBniYUr+WymXUadDKqC5JlR3XC321Y9YeRq4VzW9v493kHMB65jUr9TU/Qr6cf9tveC
X4XSQRjbgbMEHMUfpIBvFSDJ3gyICh3WZlXi/EjJKSZp4A==
-----END CERTIFICATE-----
/* ISRG Root X1 (Let's Encrypt - rotation fallback) */
-----BEGIN CERTIFICATE-----
MIIFazCCA1OgAwIBAgIRAIIQz7DSQONZRGPgu2OCiwAwDQYJKoZIhvcNAQELBQAwTzELMAkGA1UE
BhMCVVMxKTAnBgNVBAoTIEludGVybmV0IFNlY3VyaXR5IFJlc2VhcmNoIEdyb3VwMRUwEwYDVQQD
EwxJU1JHIFJvb3QgWDEwHhcNMTUwNjA0MTEwNDM4WhcNMzUwNjA0MTEwNDM4WjBPMQswCQYDVQQG
EwJVUzEpMCcGA1UEChMgSW50ZXJuZXQgU2VjdXJpdHkgUmVzZWFyY2ggR3JvdXAxFTATBgNVBAMT
DElTUkcgUm9vdCBYMTCCAiIwDQYJKoZIhvcNAQEBBQADggIPADCCAgoCggIBAK3oJHP0FDfzm54r
Vygch77ct984kIxuPOZXoHj3dcKi/vVqbvYATyjb3miGbESTtrFj/RQSa78f0uoxmyF+0TM8ukj1
3Xnfs7j/EvEhmkvBioZxaUpmZmyPfjxwv60pIgbz5MDmgK7iS4+3mX6UA5/TR5d8mUgjU+g4rk8K
b4Mu0UlXjIB0ttov0DiNewNwIRt18jA8+o+u3dpjq+sWT8KOEUt+zwvo/7V3LvSye0rgTBIlDHCN
Aymg4VMk7BPZ7hm/ELNKjD+Jo2FR3qyHB5T0Y3HsLuJvW5iB4YlcNHlsdu87kGJ55tukmi8mxdAQ
4Q7e2RCOFvu396j3x+UCB5iPNgiV5+I3lg02dZ77DnKxHZu8A/lJBdiB3QW0KtZB6awBdpUKD9jf
1b0SHzUvKBds0pjBqAlkd25HN7rOrFleaJ1/ctaJxQZBKT5ZPt0m9STJEadao0xAH0ahmbWnOlFu
hjuefXKnEgV4We0+UXgVCwOPjdAvBbI+e0ocS3MFEvzG6uBQE3xDk3SzynTnjh8BCNAw1FtxNrQH
usEwMFxIt4I7mKZ9YIqioymCzLq9gwQbooMDQaHWBfEbwrbwqHyGO0aoSCqI3Haadr8faqU9GY/r
OPNk3sgrDQoo//fb4hVC1CLQJ13hef4Y53CIrU7m2Ys6xt0nUW7/vGT1M0NPAgMBAAGjQjBAMA4G
A1UdDwEB/wQEAwIBBjAPBgNVHRMBAf8EBTADAQH/MB0GA1UdDgQWBBR5tFnme7bl5AFzgAiIyBpY
9umbbjANBgkqhkiG9w0BAQsFAAOCAgEAVR9YqbyyqFDQDLHYGmkgJykIrGF1XIpu+ILlaS/V9lZL
ubhzEFnTIZd+50xx+7LSYK05qAvqFyFWhfFQDlnrzuBZ6brJFe+GnY+EgPbk6ZGQ3BebYhtF8GaV
0nxvwuo77x/Py9auJ/GpsMiu/X1+mvoiBOv/2X/qkSsisRcOj/KKNFtY2PwByVS5uCbMiogziUwt
hDyC3+6WVwW6LLv3xLfHTjuCvjHIInNzktHCgKQ5ORAzI4JMPJ+GslWYHb4phowim57iaztXOoJw
TdwJx4nLCgdNbOhdjsnvzqvHu7UrTkXWStAmzOVyyghqpZXjFaH3pO3JLF+l+/+sKAIuvtd7u+Nx
e5AW0wdeRlN8NwdCjNPElpzVmbUq4JUagEiuTDkHzsxHpFKVK7q4+63SM1N95R1NbdWhscdCb+ZA
JzVcoyi3B43njTOQ5yOf+1CceWxG1bQVs5ZufpsMljq4Ui0/1lvh+wjChP4kqKOJ2qxq4RgqsahD
YVvTH9w7jXbyLeiNdd8XM2w9U/t7y0Ff/9yi0GE44Za4rF2LN9d11TPAmRGunUHBcnWEvgJBQl9n
JEiU0Zsnvgc/ubhPgXRR4Xq37Z0j4r7g1SgEEzwxA57demyPxgcYxn/eR44/KJ4EBs+lVDR3veyJ
m+kXQ99b21/+jh5Xos1AnX5iItreGCc=
-----END CERTIFICATE-----
)PEM";
void configureSupabaseTLS(WiFiClientSecure& client) {
#if PLANTAE_ALLOW_INSECURE_TLS
  client.setInsecure();
#else
  client.setCACert(SUPABASE_TRUSTED_ROOTS);
#endif
}
bool supabaseHttpBegin(HTTPClient& https, WiFiClientSecure& client, const char* path) {
  https.setConnectTimeout(3500);
  https.setTimeout(5000);
  String url = String("https://") + SUPABASE_HOST + String(path);
  return https.begin(client, url);
}

// Read a short error body WITHOUT the possibility of hanging.
//
// This used to be a bare https.getString(). On a connection that never
// produces a byte -- a transport error, a half-open TLS socket -- getString()
// sits in Stream::timedRead() polling NetworkClientSecure::available(), which
// calls mbedtls_ssl_read() and DOES NOT YIELD. That starves the idle task on
// core 0 and the task watchdog aborts the device.
//
// It was not a transient. journalUploadBatch() deliberately leaves its
// watermark unmoved when an upload fails, so the same batch was retried on
// every boot, hung again, and rebooted again -- a self-perpetuating loop that
// survived power cycles and reflashes because the backlog lives in LittleFS.
// Diagnosed from a CPU0 backtrace: cloudWorkerTask -> journalUploadBatch ->
// supabaseErrorBody -> getString -> timedRead -> mbedtls_ssl_read.
//
// Bounded three ways: only called when the server actually replied, capped in
// time, capped in length, and it yields between polls.
// Will the server refuse this same request identically on every retry?
//
// A 4xx says the request itself is wrong -- a row that breaks a constraint, a
// label the database does not know. 401/403 are credentials, 408/429 are
// timing; an operator or a wait can cure those, so they are not counted.
// Anything else in the 4xx range is permanent, and a queue that retries it
// forever is a queue that has stopped.
static inline bool httpRejectIsPermanent(int code) {
  return code >= 400 && code < 500 &&
         code != 401 && code != 403 && code != 408 && code != 429;
}

String supabaseErrorBody(HTTPClient& https) {
  String body;
  WiFiClient* stream = https.getStreamPtr();
  if (!stream) return body;
  const uint32_t deadline = millis() + 1200UL;
  while (body.length() < 320 && (int32_t)(deadline - millis()) > 0) {
    const int avail = stream->available();
    if (avail <= 0) {
      if (!stream->connected()) break;
      vTaskDelay(pdMS_TO_TICKS(20));   // the yield the old path never made
      continue;
    }
    while (stream->available() && body.length() < 320) {
      const int c = stream->read();
      if (c < 0) break;
      body += (char)c;
    }
  }
  return body;
}
void loadSupabaseApiKey() {
  if (nvsLock()) {
    prefs.begin("plantae_sys", true);
    String key = prefs.getString("sb_api_key", "");
    key.trim();
    if (key.length() == 0) key = SUPABASE_DEFAULT_KEY;
    key.toCharArray(supabaseApiKey, sizeof(supabaseApiKey));
    prefs.end();
    nvsUnlock();
  }
}

void saveSupabaseApiKey(const String& key) {
  if (nvsLock()) {
    prefs.begin("plantae_sys", false);
    prefs.putString("sb_api_key", key);
    prefs.end();
    nvsUnlock();
  }
  key.toCharArray(supabaseApiKey, sizeof(supabaseApiKey));
}

void initializeDeviceIdentity() {
  uint8_t mac[6] = {0};
  WiFi.macAddress(mac);
  snprintf(cloudUUID, sizeof(cloudUUID), "PLT-%02X%02X%02X%02X%02X%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

  if (nvsLock()) {
    prefs.begin("plantae_id", false);
    String stored = prefs.getString("token", "");
    if (stored.length() >= 20) {
      stored.toCharArray(cloudToken, sizeof(cloudToken));
    } else {
      uint32_t r0 = esp_random();
      uint32_t r1 = esp_random();
      uint32_t r2 = esp_random();
      uint32_t r3 = esp_random();
      snprintf(cloudToken, sizeof(cloudToken), "SEC-%08lX%08lX%08lX%08lX",
               (unsigned long)r0, (unsigned long)r1, (unsigned long)r2, (unsigned long)r3);
      prefs.putString("token", String(cloudToken));
    }
    prefs.end();
    nvsUnlock();
  }
}

bool probeSupabaseTransport() {
  lastCloudTransport = "dns";
  lastCloudResolvedIp = "";

  if (WiFi.status() != WL_CONNECTED) {
    lastCloudTransport = "wifi_not_connected";
    lastCloudError = "Wi-Fi is not connected.";
    return false;
  }

  IPAddress ip;
  if (WiFi.hostByName(SUPABASE_HOST, ip) != 1) {
    lastCloudTransport = "dns_failed";
    lastCloudError = "DNS lookup failed for Supabase host.";
    return false;
  }
  lastCloudResolvedIp = ip.toString();

  if (!networkTimeValid) {
    ensureNetworkTime();
    if (!networkTimeValid) {
      lastCloudTransport = "ntp_failed";
      lastCloudError = "NTP time is not synchronized.";
      return false;
    }
  }

  WiFiClientSecure probeClient;
  configureSupabaseTLS(probeClient);
  probeClient.setTimeout(5000);

#if PLANTAE_ALLOW_INSECURE_TLS
  lastCloudTransport = "tls_insecure";
#else
  lastCloudTransport = "tls_verified";
#endif

  if (!probeClient.connect(SUPABASE_HOST, 443)) {
    lastCloudTransport = "tls_failed";
    lastCloudError = "Could not connect to Supabase:443.";
    probeClient.stop();
    return false;
  }

  probeClient.stop();
  lastCloudError = "";
  return true;
}

void ensureNetworkTime() {
  if (WiFi.status() != WL_CONNECTED) return;
  time_t now = time(nullptr);
  if (now > 1700000000) {
    networkTimeValid = true;
    return;
  }
  networkTimeValid = false;
  if (millis() - lastTimeSyncAttempt < 15000UL) return;
  lastTimeSyncAttempt = millis();
  configTime(0, 0, "pool.ntp.org", "time.nist.gov", "time.google.com");
  lastCloudError = "Waiting for NTP synchronization...";
}
void maintainWiFiConnection() {
  if (strlen(staSsid) == 0) return;
  if (cloudHttpBusy) return;
  if (WiFi.status() == WL_CONNECTED) return;
  if (millis() - lastWiFiAttempt < WIFI_RETRY_INTERVAL_MS) return;

  lastWiFiAttempt = millis();
  if (networkMutex && xSemaphoreTake(networkMutex, pdMS_TO_TICKS(20)) != pdTRUE) return;
  WiFi.disconnect(false, false);
  WiFi.begin(staSsid, staPassword);
  if (networkMutex) xSemaphoreGive(networkMutex);
}

void handleWiFiStatus() {
  sendLocalApiHeaders();
  bool connected = (WiFi.status() == WL_CONNECTED);
  long ageSec = (lastCloudRxAt == 0) ? -1 : (long)((millis() - lastCloudRxAt) / 1000UL);

  String cloudErr, teleErr, cmdErr, transport, resolvedIp, cmd, cmdResult;
  int cloudHttp = lastCloudHttpCode;
  int teleHttp = lastTelemetryHttpCode;
  int cmdHttp = lastCommandHttpCode;
  if (!cloudMutex || xSemaphoreTake(cloudMutex, pdMS_TO_TICKS(40)) == pdTRUE) {
    cloudErr = lastCloudError;
    teleErr = lastTelemetryError;
    cmdErr = lastCommandError;
    transport = lastCloudTransport;
    resolvedIp = lastCloudResolvedIp;
    cmd = lastCloudCommand;
    cmdResult = lastCloudCommandResult;
    cloudHttp = lastCloudHttpCode;
    teleHttp = lastTelemetryHttpCode;
    cmdHttp = lastCommandHttpCode;
    if (cloudMutex) xSemaphoreGive(cloudMutex);
  }

  String json = "{";
  json += "\"connected\":" + String(connected ? "true" : "false");
  json += ",\"status\":" + String((int)WiFi.status());
  json += ",\"ssid\":\"" + jsonEscape(String(staSsid)) + "\"";
  json += ",\"ip\":\"" + (connected ? WiFi.localIP().toString() : String("")) + "\"";
  json += ",\"rssi\":" + String(connected ? WiFi.RSSI() : 0);
  json += ",\"ap_ip\":\"" + WiFi.softAPIP().toString() + "\"";
  json += ",\"cloud_configured\":" + String(supabaseConfigured() ? "true" : "false");
  json += ",\"cloud_key_saved\":" + String(supabaseConfigured() ? "true" : "false");
  json += ",\"cloud_sync\":" + String(cloudSync ? "true" : "false");
  json += ",\"network_time_valid\":" + String(networkTimeValid ? "true" : "false");
  json += ",\"cloud_http\":" + String(cloudHttp);
  json += ",\"cloud_age_s\":" + String(ageSec);
  json += ",\"cloud_busy\":" + String(cloudHttpBusy ? "true" : "false");
  json += ",\"cloud_error\":\"" + jsonEscape(cloudErr) + "\"";
  json += ",\"transport\":\"" + jsonEscape(transport) + "\"";
  json += ",\"resolved_ip\":\"" + jsonEscape(resolvedIp) + "\"";
  json += ",\"telemetry_http\":" + String(teleHttp);
  json += ",\"telemetry_error\":\"" + jsonEscape(teleErr) + "\"";
  json += ",\"command_http\":" + String(cmdHttp);
  json += ",\"command_error\":\"" + jsonEscape(cmdErr) + "\"";
  json += ",\"cloud_command\":\"" + jsonEscape(cmd) + "\"";
  json += ",\"cloud_command_result\":\"" + jsonEscape(cmdResult) + "\"";
  json += ",\"wifi_scan_error\":\"" + jsonEscape(lastWiFiScanError) + "\"";
  json += ",\"wifi_scan_age_s\":" + String(lastWiFiScanAt == 0 ? -1L : (long)((millis() - lastWiFiScanAt) / 1000UL));
  json += ",\"telemetry_attempts\":" + String(cloudTelemetryAttempts);
  json += ",\"telemetry_successes\":" + String(cloudTelemetrySuccesses);
  // What the device is actually doing, and for how long. cloud_http alone
  // reports the last SUCCESS and goes stale the moment uploading stops.
  json += ",\"telemetry_state\":\"" + String(telemetryStateName(telemetryState)) + "\"";
  json += ",\"telemetry_nodata_cycles\":" + String(telemetryNoDataCycles);
  json += ",\"electrode_dc\":" + String(deviceStatusCode == "electrode_dc" ? "true" : "false");
  json += ",\"afe_offset_mv\":" + (isfinite(deviceAfeOffsetMv) ? String(deviceAfeOffsetMv, 0) : String("null"));
  json += ",\"telemetry_idle_s\":" +
          String(lastTelemetrySuccessAt == 0 ? -1L
                 : (long)((millis() - lastTelemetrySuccessAt) / 1000UL));
  json += ",\"command_attempts\":" + String(cloudCommandAttempts);
  json += ",\"command_successes\":" + String(cloudCommandSuccesses);
  json += ",\"boot_reset_reason\":\"" + jsonEscape(bootResetReasonText) + "\"";
  json += "}";
  server.send(200, "application/json", json);
}


void handleWiFiScan() {
  sendLocalApiHeaders();
  bool haveNetworkLock = !networkMutex || (xSemaphoreTake(networkMutex, pdMS_TO_TICKS(200)) == pdTRUE);
  if (!haveNetworkLock) {
    server.send(503, "application/json", "{\"ok\":false,\"error\":\"network busy\"}");
    return;
  }
  server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");

  // Always keep the local Plantae access point alive while using the STA
  // radio to scan for Internet-capable 2.4 GHz networks.
  WiFi.mode(WIFI_AP_STA);
  WiFi.scanDelete();
  delay(50);

  bool wasConnected = (WiFi.status() == WL_CONNECTED);

  // A failed auto-connect can leave the station radio in a transition state.
  // Releasing that state before scanning makes the scanner much more reliable.
  if (!wasConnected && strlen(staSsid) > 0) {
    WiFi.disconnect(false, false);
    delay(150);
  }

  int n = WiFi.scanNetworks(false, true, false, 300);

  // Retry once after fully clearing the previous scan result.
  if (n < 0) {
    WiFi.scanDelete();
    delay(250);
    n = WiFi.scanNetworks(false, true, false, 300);
  }

  lastWiFiScanAt = millis();

  if (n < 0) {
    int status = (int)WiFi.status();
    lastWiFiScanError = "Wi-Fi scan failed (status=" + String(status) + ").";
    WiFi.scanDelete();

    String json = "{\"ok\":false,\"status\":" + String(status) +
                  ",\"saved_ssid\":\"" + jsonEscape(String(staSsid)) +
                  "\",\"error\":\"" + jsonEscape(lastWiFiScanError) + "\"}";
    server.send(500, "application/json", json);
    if (networkMutex) xSemaphoreGive(networkMutex);
    return;
  }

  lastWiFiScanError = "";
  String json = "{\"ok\":true,\"count\":" + String(n) +
                ",\"saved_ssid\":\"" + jsonEscape(String(staSsid)) +
                "\",\"networks\":[";
  json.reserve(6000);

  bool first = true;
  for (int i = 0; i < n; i++) {
    String ssid = WiFi.SSID(i);
    if (ssid.length() == 0) continue;

    if (!first) json += ',';
    first = false;
    json += "{\"ssid\":\"" + jsonEscape(ssid) + "\",\"rssi\":" + String(WiFi.RSSI(i));
    json += ",\"channel\":" + String(WiFi.channel(i));
    json += ",\"encrypted\":" + String(WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "false" : "true") + "}";
  }
  json += "]}";

  WiFi.scanDelete();

  // Resume the previously saved STA connection after the scan if needed.
  // If the scan itself caused a temporary STA disconnect, reconnect now rather
  // than waiting for the normal 10-second reconnect interval.
  if (strlen(staSsid) > 0 && WiFi.status() != WL_CONNECTED) {
    lastWiFiAttempt = millis();
    WiFi.begin(staSsid, staPassword);
  }

  server.send(200, "application/json", json);
  if (networkMutex) xSemaphoreGive(networkMutex);
}

void handleWiFiConnect() {
  sendLocalApiHeaders();
  bool haveNetworkLock = !networkMutex || (xSemaphoreTake(networkMutex, pdMS_TO_TICKS(200)) == pdTRUE);
  if (!haveNetworkLock) {
    server.send(503, "application/json", "{\"ok\":false,\"error\":\"network busy\"}");
    return;
  }

  if (!server.hasArg("ssid")) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"SSID is required\"}");
    if (networkMutex) xSemaphoreGive(networkMutex);
    return;
  }

  String newSsid = server.arg("ssid");
  newSsid.trim();
  String newPass = server.hasArg("pass") ? server.arg("pass") : String("");

  if (newSsid.length() == 0 || newSsid.length() >= sizeof(staSsid)) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid SSID length\"}");
    if (networkMutex) xSemaphoreGive(networkMutex);
    return;
  }

  // Blank scan-password means "use the password already stored for this SSID".
  // This prevents the UI from accidentally erasing a working saved password.
  if (newPass.length() == 0 && newSsid == String(staSsid)) {
    newPass = String(staPassword);
  }

  if (newPass.length() >= sizeof(staPassword)) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"Wi-Fi password is too long\"}");
    if (networkMutex) xSemaphoreGive(networkMutex);
    return;
  }

  newSsid.toCharArray(staSsid, sizeof(staSsid));
  newPass.toCharArray(staPassword, sizeof(staPassword));

  if (nvsLock()) {
    prefs.begin("plantae_sys", false);
    prefs.putString("sta_ssid", String(staSsid));
    prefs.putString("sta_pass", String(staPassword));
    prefs.end();
    nvsUnlock();
  }

  // Drop the current STA session and start the new connection immediately.
  // The local Plantae-Hub AP remains available, so the browser does not lose
  // access to the dashboard at 192.168.4.1.
  WiFi.mode(WIFI_AP_STA);
  WiFi.disconnect(false, false);
  delay(100);
  lastWiFiAttempt = millis();
  WiFi.begin(staSsid, staPassword);

  String json = "{\"ok\":true,\"ssid\":\"" + jsonEscape(String(staSsid)) +
                "\",\"message\":\"Connecting\"}";
  server.send(200, "application/json", json);
  if (networkMutex) xSemaphoreGive(networkMutex);
}

void handleCloudPull() {
  sendLocalApiHeaders();

  bool transportOk = false;
  bool commandOk = false;
  bool telemetryOk = false;
  bool haveCloudLock = !cloudMutex || (xSemaphoreTake(cloudMutex, pdMS_TO_TICKS(100)) == pdTRUE);
  bool haveNetworkLock = !networkMutex || (xSemaphoreTake(networkMutex, pdMS_TO_TICKS(100)) == pdTRUE);
  if (haveCloudLock && haveNetworkLock) {
    cloudHttpBusy = true;
    transportOk = probeSupabaseTransport();
    commandOk = transportOk && pollDeviceCommandsFromSupabase();
    telemetryOk = transportOk && pullTelemetryFromSupabase();
    cloudHttpBusy = false;
  }
  if (networkMutex && haveNetworkLock) xSemaphoreGive(networkMutex);
  if (cloudMutex && haveCloudLock) xSemaphoreGive(cloudMutex);

  String json = "{";
  json += "\"ok\":" + String((transportOk && (commandOk || telemetryOk)) ? "true" : "false");
  json += ",\"transport\":\"" + jsonEscape(lastCloudTransport) + "\"";
  json += ",\"tls_mode\":\"" + String(PLANTAE_ALLOW_INSECURE_TLS ? "insecure_compat" : "verified") + "\"";
  json += ",\"resolved_ip\":\"" + jsonEscape(lastCloudResolvedIp) + "\"";
  json += ",\"network_time_valid\":" + String(networkTimeValid ? "true" : "false");
  json += ",\"sta_ip\":\"" + (WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String("")) + "\"";
  json += ",\"rssi\":" + String(WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0);

  json += ",\"command_ok\":" + String(commandOk ? "true" : "false");
  json += ",\"command_http\":" + String(lastCommandHttpCode);
  json += ",\"command_error\":\"" + jsonEscape(lastCommandError) + "\"";
  json += ",\"command\":\"" + jsonEscape(lastCloudCommand) + "\"";
  json += ",\"command_result\":\"" + jsonEscape(lastCloudCommandResult) + "\"";

  json += ",\"telemetry_ok\":" + String(telemetryOk ? "true" : "false");
  json += ",\"telemetry_http\":" + String(lastTelemetryHttpCode);
  json += ",\"telemetry_error\":\"" + jsonEscape(lastTelemetryError) + "\"";
  json += ",\"telemetry_payload\":" + lastCloudPayload;
  json += "}";
  server.send((commandOk || telemetryOk) ? 200 : 502, "application/json", json);
}

// -------------------------------------------------------------
// Route Handlers & Backends
// -------------------------------------------------------------
// Anything that is not one of our own routes. A request that came in through
// the access point for some other host is an OS connectivity probe (or the
// user typing any address): send it to the dashboard. Requests addressed to
// this device, on either interface, are simply unknown paths.
void handleCaptiveOrNotFound() {
  const IPAddress apIp = WiFi.softAPIP();
  const String apHost = apIp.toString();
  const bool viaAp = (server.client().localIP() == apIp);
  if (viaAp && server.hostHeader() != apHost) {
    server.sendHeader("Location", "http://" + apHost + "/", true);
    server.sendHeader("Cache-Control", "no-store");
    server.send(302, "text/plain", "");
    return;
  }
  server.send(404, "text/plain", "Not found");
}

void handleRoot() {
  sendLocalApiHeaders();
  server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
  server.sendHeader("Pragma", "no-cache");
  server.sendHeader("Expires", "0");
  server.send_P(200, "text/html", HTML_PAGE);
}

void handleLogo() {
  sendLocalApiHeaders();
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  if (LittleFS.exists("/logo.txt")) {
    File f = LittleFS.open("/logo.txt", "r");
    if (f) { server.streamFile(f, "text/plain"); f.close(); }
    else   { server.send(503, "text/plain", "logo unreadable"); }
  } else if (strlen_P(USER_BASE64_LOGO) > 15) {
    server.send_P(200, "text/plain", USER_BASE64_LOGO);
  } else {
    server.send_P(200, "text/plain", "data:image/svg+xml;utf8,<svg viewBox='0 0 660 200' xmlns='http://www.w3.org/2000/svg'><rect width='660' height='200' rx='18' fill='%23ffffff'/><g transform='translate(20,50)'><defs><linearGradient id='r' x1='12' y1='16' x2='88' y2='90' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='%234CAF50'/><stop offset='.55' stop-color='%2322A891'/><stop offset='1' stop-color='%231E9CE0'/></linearGradient><linearGradient id='l' x1='82' y1='17' x2='19' y2='83' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='%237AC143'/><stop offset='.5' stop-color='%233DAE6E'/><stop offset='1' stop-color='%231E9B96'/></linearGradient></defs><circle cx='50' cy='50' r='41' fill='none' stroke='url(%23r)' stroke-width='6'/><path d='M82 17C45 20 21 43 19 83C59 80 80 57 82 17Z' fill='url(%23l)' stroke='%23ffffff' stroke-width='2.6' stroke-linejoin='round'/><path d='M82 17C80 57 59 80 19 83C46 66 68 44 82 17Z' fill='%23ffffff' fill-opacity='.16'/><polyline points='25,63 36,63 40,56 44,72 49,37 54,67 58,58 72,58' fill='none' stroke='%23ffffff' stroke-width='3.4' stroke-linecap='round' stroke-linejoin='round'/></g><text x='146' y='118' font-family='sans-serif' font-size='86' font-weight='900' fill='%230E4732'>Plantae</text><text x='150' y='160' font-family='sans-serif' font-size='19' font-weight='700' letter-spacing='2.8' fill='%23158777'>PLANTS &#8226; SIGNALS &#8226; INSIGHTS</text></svg>");
  }
}

// GET /selftest -- run the arithmetic assertions on the real binary.
//
// Not a substitute for the bench, and it measures nothing: it checks that
// the pure functions still do what they did when the bugs were fixed. It
// runs on the device rather than a laptop because there is no host
// compiler here yet, and because this way it exercises the exact float
// behaviour of the exact build that is flashed.
struct SelfTestAcc { String rows; int run; };

static void selfTestCollect(void* ctx, const char* name, bool pass, const char* detail) {
  SelfTestAcc* a = (SelfTestAcc*)ctx;
  if (a->run++) a->rows += ',';
  a->rows += "{\"check\":\"";
  a->rows += name;
  a->rows += "\",\"pass\":";
  a->rows += pass ? "true" : "false";
  if (!pass && detail) { a->rows += ",\"detail\":\""; a->rows += detail; a->rows += "\""; }
  a->rows += '}';
}

void handleSelfTest() {
  sendLocalApiHeaders();
  SelfTestAcc acc; acc.run = 0; acc.rows.reserve(2048);
  const int failed = plantaeSelfTest(selfTestCollect, &acc);
  String j = "{\"ok\":";
  j += (failed == 0) ? "true" : "false";
  j += ",\"checks_run\":" + String(acc.run);
  j += ",\"checks_failed\":" + String(failed);
  j += ",\"results\":[" + acc.rows + "]}";
  server.send(200, "application/json", j);
}

#define LOGO_MAX_BYTES 24576u

void handleSaveLogo() {
  sendLocalApiHeaders();
  if (!server.hasArg("plain")) {
    server.send(400, "text/plain", "Error");
    return;
  }
  // Unauthenticated, and it writes to the same 128 kB filesystem the offline
  // journal lives on: an oversized body here costs stored readings. The same
  // hole was closed on /save_nodes and left open on this one.
  const String body = server.arg("plain");
  if (body.length() == 0 || body.length() > LOGO_MAX_BYTES ||
      !body.startsWith("data:image/")) {
    server.send(413, "text/plain", "logo must be a data:image/ URI of at most 24 kB");
    return;
  }
  File f = LittleFS.open("/logo.txt", FILE_WRITE);
  const bool ok = f && (f.print(body) == body.length());
  if (f) f.close();
  if (!ok) LittleFS.remove("/logo.txt");   // never leave half a logo behind
  server.send(ok ? 200 : 507, "text/plain", ok ? "OK" : "could not store the logo");
}

// -------------------------------------------------------------
// Node configuration persistence
//
// /save_nodes has always written the dashboard's JSON straight to LittleFS,
// but nothing ever read it back. numActivePlants was initialised to 2 and
// never assigned anywhere in the sketch, so:
//   * renaming a node, or retuning its min/max window, had no effect on the
//     firmware -- only on what the dashboard redisplayed;
//   * nodes 3 and 4 could never be brought online, making MAX_PLANTS 4 dead
//     capacity.
// applyNodeConfigJson() closes that loop.
//
// GPIO assignment is deliberately NOT taken from the file. Re-pointing an
// LEDC drive channel at an arbitrary pin from an unauthenticated web form can
// attach a PWM generator to the flash/PSRAM bus and brick the module. The
// pinout stays compile-time, guarded by plantGpioIsSafe().
// -------------------------------------------------------------
String extractJsonStringField(const String& json, const String& field);
String extractJsonScalar(const String& json, const String& field);

bool applyNodeConfigJson(const String& json) {
  uint8_t applied = 0;
  int depth = 0;
  int objStart = -1;
  bool inString = false;
  bool escaped = false;

  for (unsigned int i = 0; i < json.length() && applied < MAX_PLANTS; ++i) {
    const char c = json[i];

    if (escaped)            { escaped = false; continue; }
    if (c == '\\')          { escaped = true;  continue; }
    if (c == '"')           { inString = !inString; continue; }
    if (inString)           { continue; }

    if (c == '{') {
      if (depth == 0) objStart = (int)i;
      depth++;
    } else if (c == '}') {
      depth--;
      if (depth == 0 && objStart >= 0) {
        const String obj = json.substring(objStart, i + 1);
        PlantChannel& p = plants[applied];

        const String name = extractJsonStringField(obj, "name");
        if (name.length() > 0) {
          name.toCharArray(p.name, sizeof(p.name));
          p.name[sizeof(p.name) - 1] = '\0';
        }

        const String variety = extractJsonStringField(obj, "variety");
        if (variety.length() > 0) {
          variety.toCharArray(p.variety, sizeof(p.variety));
          p.variety[sizeof(p.variety) - 1] = '\0';
        }

        const String minS = extractJsonScalar(obj, "min");
        const String maxS = extractJsonScalar(obj, "max");
        if (minS.length() > 0 && maxS.length() > 0) {
          const float lo = minS.toFloat();
          const float hi = maxS.toFloat();
          // Ignore an inverted or degenerate window rather than storing it;
          // a zero-width band makes every downstream health band meaningless.
          if (isfinite(lo) && isfinite(hi) && lo > 0.0f && hi > lo) {
            p.minZ = lo;
            p.maxZ = hi;
          }
        }

        applied++;
        objStart = -1;
      }
    }
  }

  if (applied == 0) return false;

  // Only count nodes whose drive pin is usable on this build.
  uint8_t usable = 0;
  for (uint8_t i = 0; i < applied; ++i) {
    if (plantGpioIsSafe(plants[i].gpio)) usable++;
    else break;   // channels are contiguous; stop at the first unusable pin
  }
  if (usable == 0) return false;

  if (measurementMutex && xSemaphoreTake(measurementMutex, pdMS_TO_TICKS(300)) == pdTRUE) {
    numActivePlants = usable;
    if (activePlantIndex >= numActivePlants) activePlantIndex = 0;
    xSemaphoreGive(measurementMutex);
  } else {
    numActivePlants = usable;
    if (activePlantIndex >= numActivePlants) activePlantIndex = 0;
  }

  return true;
}

void loadNodeConfig() {
  if (!LittleFS.exists("/nodes_config.json")) return;
  File f = LittleFS.open("/nodes_config.json", "r");
  if (!f) return;
  if (f.size() == 0 || f.size() > 4096) { f.close(); return; }
  const String json = f.readString();
  f.close();
  applyNodeConfigJson(json);
}

void handleGetNodes() {
  sendLocalApiHeaders();
  File cfg = LittleFS.exists("/nodes_config.json")
    ? LittleFS.open("/nodes_config.json", "r")
    : File();
  // exists() and open() can disagree (a concurrent save, a corrupt entry), and
  // streamFile() on an invalid File is undefined. Fall through to the
  // generated body instead of serving nothing.
  if (cfg && cfg.size() > 0) {
    server.streamFile(cfg, "application/json");
    cfg.close();
  } else {
    if (cfg) cfg.close();
    String json = "[";
    for (int i = 0; i < numActivePlants; i++) {
      if (i > 0) json += ",";
      json += "{\"id\":" + String(i) + ",\"gpio\":" + String(plants[i].gpio) + ",\"name\":\"" + jsonEscape(String(plants[i].name)) + "\",\"variety\":\"" + jsonEscape(String(plants[i].variety)) + "\",\"min\":" + String(plants[i].minZ) + ",\"avg\":" + String((plants[i].minZ + plants[i].maxZ)/2.0) + ",\"max\":" + String(plants[i].maxZ) + "}";
    }
    json += "]";
    server.send(200, "application/json", json);
  }
}

void handleSaveNodes() {
  sendLocalApiHeaders();
  if (!server.hasArg("plain")) {
    server.send(400, "application/json",
      "{\"ok\":false,\"error\":\"request body is required\"}");
    return;
  }

  const String body = server.arg("plain");

  // Bound the write. This endpoint is unauthenticated and its output is
  // streamed straight back by /get_nodes, so an oversized or non-array body
  // was previously enough to fill the filesystem.
  if (body.length() == 0 || body.length() > 4096) {
    server.send(413, "application/json",
      "{\"ok\":false,\"error\":\"node configuration must be 1..4096 bytes\"}");
    return;
  }

  String trimmed = body;
  trimmed.trim();
  if (!trimmed.startsWith("[") || !trimmed.endsWith("]")) {
    server.send(400, "application/json",
      "{\"ok\":false,\"error\":\"expected a JSON array of node objects\"}");
    return;
  }

  // Apply before persisting, so a config the firmware cannot use is never
  // written to flash and then reloaded on every subsequent boot.
  if (!applyNodeConfigJson(trimmed)) {
    server.send(422, "application/json",
      "{\"ok\":false,\"error\":\"no usable node definitions were found\"}");
    return;
  }

  File f = LittleFS.open("/nodes_config.json", FILE_WRITE);
  if (!f) {
    server.send(500, "application/json",
      "{\"ok\":false,\"error\":\"could not open node configuration for writing\"}");
    return;
  }
  f.print(trimmed);
  f.close();

  String json = "{\"ok\":true,\"active_nodes\":";
  json += String(numActivePlants);
  json += "}";
  server.send(200, "application/json", json);
}

// Capture the reference channel's Vpp as the gain baseline.
//
// Run this immediately after calibrating, with the reference resistor in
// place: it records the gain regime the calibration belongs to, and every
// later correction pulls the instrument back to this instant. Re-run it only
// after recalibrating or changing the reference resistor -- running it while
// the instrument has already drifted would bake that drift in as "correct".
void handleDriftBaseline() {
  sendLocalApiHeaders();

  if (driftRefNode >= MAX_PLANTS) {
    server.send(400, "application/json",
      "{\"ok\":false,\"error\":\"no reference node is selected\"}");
    return;
  }
  if (!adsConnected) {
    server.send(503, "application/json",
      "{\"ok\":false,\"error\":\"ADS1115 not detected\"}");
    return;
  }
  if (!hwAcquire(3000)) {
    server.send(503, "application/json",
      "{\"ok\":false,\"error\":\"the acquisition task did not release the hardware within 3 s\"}");
    return;
  }

  // Deliberately NOT the precise window, even though this is a careful
  // measurement. The gain estimate is a ratio against the live loop's
  // readings, so the baseline has to be taken in the live loop's regime;
  // borrowing the precise window here would risk baking a window-dependent
  // difference in as a permanent correction. The precision that window would
  // have given is recovered by repetition instead -- 15 reads and the MEDIAN,
  // so a single disturbed reading cannot move the baseline either.
  precisionCalibrationInProgress = true;

  const uint8_t node = driftRefNode;
  enablePlantDriveFreq(node, cfgDriveHz);
  delay(PRECISION_CHANNEL_SETTLE_MS);

  const uint8_t REPEATS = 15;
  float obs[15];
  uint8_t got = 0;
  for (uint8_t i = 0; i < REPEATS; ++i) {
    float n = 0.0f, q = 0.0f;
    const float v = measurePrecisionVpp(node, n, q);
    if (isfinite(v) && v > 0.0f) obs[got++] = v;
  }

  disableAllDrives();
  precisionCalibrationInProgress = false;
  lastDrivenChannel = 0xFF;
  driftMarkDisturbed();
  hwRelease();

  if (got < 3) {
    server.send(422, "application/json",
      "{\"ok\":false,\"error\":\"the reference channel did not return a usable signal -- check that the resistor is connected to that node\"}");
    return;
  }

  sortFloatArray(obs, got);
  const float med = medianFloat(obs, got);
  const float spreadPct = 100.0f * (obs[got-1] - obs[0]) / max(med, 0.001f);

  driftRefBaseVpp       = med;
  driftRefBaseWindowMs  = cfgFastWindowMs;   // the regime this baseline belongs to
  driftGain             = 1.0f;   // by definition, we are now AT the baseline
  driftGainRaw          = 1.0f;
  driftUpdates          = 0;
  driftRefRejected      = false;
  saveManualConfig();

  String j = "{\"ok\":true,\"node\":" + String((int)node);
  j += ",\"base_vpp\":" + String(med, 4);
  j += ",\"samples\":" + String((int)got);
  j += ",\"spread_pct\":" + String(spreadPct, 2);
  j += ",\"ref_ohms\":" + String(driftRefOhms, 1);
  j += "}";
  server.send(200, "application/json", j);
}

void handleGetSettings() {
  sendLocalApiHeaders();
  String json = "{";
  json += "\"precision_mode\":1";
  json += ",\"soil_dry\":" + String(soilDryRaw);
  json += ",\"soil_wet\":" + String(soilWetRaw);
  json += ",\"alpha\":" + String(ewmaAlpha, 2);
  json += ",\"log_int\":" + String(flashLogIntervalMs / 1000UL);
  json += ",\"push_int\":" + String(cloudPushIntervalMs / 1000UL);
  json += ",\"ssid\":\"" + jsonEscape(String(staSsid)) + "\"";
  json += ",\"has_pass\":" + String(strlen(staPassword) > 0 ? "true" : "false");
  json += ",\"c_uuid\":\"" + jsonEscape(String(cloudUUID)) + "\"";

  // The pairing token is this device's only credential: anyone holding it can
  // forge telemetry into the owner's Supabase account. It used to be returned
  // unconditionally to any unauthenticated caller. Now it is only revealed to
  // a client on the SoftAP subnet that explicitly asks for it, and the
  // dashboard asks only on the pairing screen.
  const bool revealToken = server.hasArg("reveal") &&
                           server.arg("reveal") == "1" &&
                           requestIsFromSoftAP();
  if (revealToken) {
    json += ",\"c_tok\":\"" + jsonEscape(String(cloudToken)) + "\"";
    json += ",\"c_tok_revealed\":true";
    json += ",\"pin\":\"" + adminPin + "\"";
  } else {
    json += ",\"c_tok\":\"" + jsonEscape(maskedCloudToken()) + "\"";
    json += ",\"c_tok_revealed\":false";
  }
  json += ",\"c_sync\":" + String(cloudSync ? 1 : 0);
  json += ",\"cloud_configured\":" + String(supabaseConfigured() ? "true" : "false");
  json += "}";
  server.send(200, "application/json", json);
}

void handleSaveSettings() {
  bool haveNetworkLock = !networkMutex || (xSemaphoreTake(networkMutex, pdMS_TO_TICKS(200)) == pdTRUE);
  if (!haveNetworkLock) {
    server.send(503, "text/plain", "network busy");
    return;
  }
  const int prevSoilDry = soilDryRaw;
  const int prevSoilWet = soilWetRaw;
  if (server.hasArg("soil_dry"))  soilDryRaw = server.arg("soil_dry").toInt();
  if (server.hasArg("soil_wet"))  soilWetRaw = server.arg("soil_wet").toInt();
  if (server.hasArg("alpha"))     ewmaAlpha  = server.arg("alpha").toFloat();
  if (server.hasArg("log_int"))   flashLogIntervalMs = server.arg("log_int").toInt() * 1000;
  if (server.hasArg("push_int"))  cloudPushIntervalMs = (unsigned long)server.arg("push_int").toInt() * 1000UL;
  if (server.hasArg("ssid")) {
    String s = server.arg("ssid");
    s.trim();
    if (s.length() < sizeof(staSsid)) s.toCharArray(staSsid, sizeof(staSsid));
  }
  if (server.hasArg("pass")) {
    String p = server.arg("pass");
    if (p.length() > 0 && p.length() < sizeof(staPassword)) p.toCharArray(staPassword, sizeof(staPassword));
  }
  if (server.hasArg("sb_api_key")) {
    String k = server.arg("sb_api_key");
    k.trim();
    if (k.length() > 0 && k.length() < sizeof(supabaseApiKey)) saveSupabaseApiKey(k);
  }
  if (server.hasArg("c_sync"))    cloudSync  = (server.arg("c_sync") == "1");

  soilDryRaw = constrain(soilDryRaw, -32768, 32767);
  soilWetRaw = constrain(soilWetRaw, -32768, 32767);
  // Equal endpoints collapse the moisture scale. Say so instead of accepting a
  // setting that quietly turns the soil channel off.
  if (soilDryRaw == soilWetRaw) {
    soilDryRaw = prevSoilDry;   // the fields were written before validation
    soilWetRaw = prevSoilWet;
    if (networkMutex) xSemaphoreGive(networkMutex);
    sendLocalApiHeaders();
    server.send(400, "text/plain", "soil dry and wet reference counts must differ");
    return;
  }
  ewmaAlpha = constrain(ewmaAlpha, 0.01f, 0.99f);
  flashLogIntervalMs = constrain(flashLogIntervalMs, 1000UL, 60000UL);
  cloudPushIntervalMs = constrain(cloudPushIntervalMs,
                                  CLOUD_PUSH_MIN_S * 1000UL, CLOUD_PUSH_MAX_S * 1000UL);

  if (nvsLock()) {
    prefs.begin("plantae_sys", false);
    prefs.putInt("soil_dry", soilDryRaw);
    prefs.putInt("soil_wet", soilWetRaw);
    prefs.putFloat("alpha", ewmaAlpha);
    prefs.putULong("flash_int", flashLogIntervalMs);
    prefs.putULong("push_int", cloudPushIntervalMs);
    prefs.putString("sta_ssid", String(staSsid));
    prefs.putString("sta_pass", String(staPassword));
    prefs.putBool("c_sync", cloudSync);
    prefs.end();
    nvsUnlock();
  }

  if (strlen(staSsid) > 0) {
    WiFi.begin(staSsid, staPassword);
  }

  // Start NTP as soon as STA is connected; synchronization continues asynchronously.
  if (WiFi.status() == WL_CONNECTED) ensureNetworkTime();

  sendLocalApiHeaders();
  server.send(200, "text/plain", "OK");
  if (networkMutex) xSemaphoreGive(networkMutex);
}


// Manual configuration.
//
// Excitation frequency, integration window, dwell and the sweep interval all
// change what the instrument IS, so they were compile-time constants. Anyone
// wanting a slower, quieter measurement (or a faster, noisier one) had to
// rebuild the firmware. They are now settable at runtime and persisted, with
// the same bounds the code relies on enforced here rather than assumed.
#define OBS_QUEUE_MAX 12
#define OBS_REJECT_LIMIT 20

struct PendingObservation {
  char     label[24];
  char     note[64];
  uint8_t  node;
  int8_t   severity;      // -1 when not stated
  uint32_t epoch;         // 0 when the clock was not set
  // 640, not 400: the worst-case feature JSON measures 523 bytes with every
  // field populated. At 400 it was silently truncated by toCharArray, which
  // produces malformed JSON and the RPC rejects the whole observation -- and
  // it would only have happened once the layer profile and tissue R/C were
  // actually populated, so it would have looked like an intermittent fault.
  char     features[640]; // JSON object, built at the moment of labelling
  uint8_t  rejects;       // times the server refused this one outright
  bool     used;
};
PendingObservation obsQueue[OBS_QUEUE_MAX] = {};

// The instrument's state at the instant a label is applied. This is what a
// training script will actually learn from, so it has to be captured HERE
// rather than looked up later -- by the time the row is uploaded the plant
// has moved on.
static String buildObservationFeatures(uint8_t n) {
  if (n >= MAX_PLANTS) n = 0;
  String j = "{";
  j += "\"z_ohm\":";            j += (plants[n].filteredZ > 0.0f) ? String(plants[n].filteredZ, 1) : String("null");
  j += ",\"vpp_mv\":";          j += isfinite(plants[n].vpp) ? String(plants[n].vpp, 3) : String("null");
  j += ",\"sigma_pct\":";       j += isfinite(precisionSigmaPct[n]) ? String(precisionSigmaPct[n], 3) : String("null");
  j += ",\"quality_pct\":";     j += isfinite(plants[n].measurementQuality) ? String(plants[n].measurementQuality, 1) : String("null");
  j += ",\"contact_pct\":";     j += isfinite(contactQualityPct[n]) ? String(contactQualityPct[n], 1) : String("null");
  j += ",\"baseline_ohm\":";    j += (baselineZ[n] > 0.0f) ? String(baselineZ[n], 1) : String("null");
  j += ",\"stress_pct\":";      j += stressJson(n);
  j += ",\"diurnal_amp_pct\":"; j += (diurnalAmpPct[n] > 0.0f) ? String(diurnalAmpPct[n], 2) : String("null");
  j += plantTrendsJson(n);
  j += ",\"tissue_r_ohm\":";    j += isfinite(tissueR[n]) ? String(tissueR[n], 1) : String("null");
  j += ",\"tissue_c_nf\":";     j += isfinite(tissueCnF[n]) ? String(tissueCnF[n], 3) : String("null");
  j += ",\"tissue_phase_deg\":";j += isfinite(tissuePhaseDeg[n]) ? String(tissuePhaseDeg[n], 2) : String("null");
  j += ",\"layer_outer_ohm\":"; j += isfinite(layerOuterOhm[n]) ? String(layerOuterOhm[n], 1) : String("null");
  j += ",\"layer_inner_ohm\":"; j += isfinite(layerInnerOhm[n]) ? String(layerInnerOhm[n], 1) : String("null");
  j += ",\"layer_ratio\":";     j += isfinite(layerRatio[n]) ? String(layerRatio[n], 4) : String("null");
  j += ",\"novelty\":";         j += noveltyJson(n);
  j += ",\"ml_samples\":" + String(mlSamples[n]);
  j += ",\"device_diagnosis\":\"" + String(dxName(plantDx[n])) + "\"";
  // Full per-feature detail. Only on this endpoint -- it is a diagnostic
  // view for one node, so the size is affordable here and not in /live.
  j += ",\"ml_features\":" + mlFeaturesJson(n);
  j += ",\"soil_pct\":";        j += (soilSensorPresent && currentSoilPercent >= 0) ? String(currentSoilPercent) : String("null");
  j += ",\"temperature_c\":";   j += isfinite(currentTemperatureC) ? String(currentTemperatureC, 2) : String("null");
  j += ",\"temperature_source\":\"" + temperatureSource + "\"";
  j += ",\"warm_up\":"; j += warmUpNow() ? "true" : "false";
  j += ",\"uptime_ms\":" + String(millis());
  j += ",\"drive_hz\":" + String(cfgDriveHz);
  j += ",\"firmware\":\"" + String(PLANTAE_FIRMWARE_VERSION) + "\"";
  j += "}";
  return j;
}

static bool queueObservation(uint8_t node, const String& label, int severity,
                             const String& note) {
  for (uint8_t i = 0; i < OBS_QUEUE_MAX; ++i) {
    if (obsQueue[i].used) continue;
    PendingObservation& o = obsQueue[i];
    memset(&o, 0, sizeof(o));
    label.toCharArray(o.label, sizeof(o.label));
    note.toCharArray(o.note, sizeof(o.note));
    o.node = node;
    o.severity = (int8_t)severity;
    o.epoch = networkTimeValid ? (uint32_t)time(nullptr) : 0;
    const String feat = buildObservationFeatures(node);
    if (feat.length() >= sizeof(o.features)) {
      // Never store a truncated fragment: it would upload as invalid JSON.
      // Record the label with an empty feature set instead, which is honest
      // and still useful as ground truth.
      strcpy(o.features, "{}");
    } else {
      feat.toCharArray(o.features, sizeof(o.features));
    }
    o.used = true;
    return true;
  }
  return false;   // queue full
}

static uint8_t observationsPending() {
  uint8_t n = 0;
  for (uint8_t i = 0; i < OBS_QUEUE_MAX; ++i) if (obsQueue[i].used) ++n;
  return n;
}

// Forward one queued observation. Returns true when the queue advanced.
static bool uploadOneObservation() {
  if (WiFi.status() != WL_CONNECTED || !supabaseConfigured()) return false;

  int idx = -1;
  for (uint8_t i = 0; i < OBS_QUEUE_MAX; ++i) if (obsQueue[i].used) { idx = i; break; }
  if (idx < 0) return false;
  PendingObservation& o = obsQueue[idx];

  String body = "{\"p_device_id\":\"" + jsonEscape(String(cloudUUID)) +
                "\",\"p_device_token\":\"" + jsonEscape(String(cloudToken)) +
                "\",\"p_node_index\":" + String(o.node) +
                ",\"p_label\":\"" + jsonEscape(String(o.label)) + "\"";
  if (o.severity >= 0) body += ",\"p_severity\":" + String((int)o.severity);
  if (o.note[0])       body += ",\"p_note\":\"" + jsonEscape(String(o.note)) + "\"";
  body += ",\"p_features\":" + String(o.features);
  if (o.epoch > 1700000000UL)
    body += ",\"p_observed_at\":\"" + isoUtcFromEpoch((time_t)o.epoch) + "\"";
  body += "}";

  WiFiClientSecure client;
  HTTPClient https;
  configureSupabaseTLS(client);
  if (!supabaseHttpBegin(https, client, "/rest/v1/rpc/push_plant_observation")) return false;
  https.addHeader("Content-Type", "application/json");
  https.addHeader("Accept", "application/json");
  addSupabaseAuthHeaders(https);
  const int code = https.POST(body);
  const bool ok = (code >= 200 && code < 300);
  if (!ok) lastCloudError = "observation HTTP " + String(code) + ": " + supabaseErrorBody(https);
  https.end();

  if (ok) {
    o.used = false;         // only drop it once the server has it
  } else if (httpRejectIsPermanent(code) && ++o.rejects >= OBS_REJECT_LIMIT) {
    // The upload always takes the first used slot, so one label the server
    // will never accept held every later label behind it. Let it go, and
    // say so where the portal shows it.
    lastCloudError = "observation '" + String(o.label) + "' refused " +
                     String(OBS_REJECT_LIMIT) + " times (HTTP " + String(code) +
                     ") and discarded";
    o.used = false;
  }
  return ok;
}

// Local API. Labels can be entered with no network; they queue and go later.
void handleObserve() {
  sendLocalApiHeaders();

  int node = server.hasArg("node") ? server.arg("node").toInt() : 0;
  if (node < 0 || node >= MAX_PLANTS) node = 0;

  String label = server.hasArg("label") ? server.arg("label") : "";
  label.trim(); label.toLowerCase();

  // Same allow-list the database enforces, so a bad label fails here with a
  // readable message instead of failing silently on upload much later.
  const char* ALLOWED[] = {"healthy","water_deficit","overwatered","root_failure",
                           "membrane_loss","maceration","nutrient_deficiency",
                           "pest_damage","disease_other","unknown"};
  bool okLabel = false;
  for (uint8_t i = 0; i < sizeof(ALLOWED)/sizeof(ALLOWED[0]); ++i)
    if (label == ALLOWED[i]) { okLabel = true; break; }
  if (!okLabel) {
    server.send(400, "application/json",
      "{\"ok\":false,\"error\":\"unknown label; expected one of healthy, water_deficit, "
      "overwatered, root_failure, membrane_loss, maceration, nutrient_deficiency, "
      "pest_damage, disease_other, unknown\"}");
    return;
  }

  int severity = server.hasArg("severity") ? server.arg("severity").toInt() : -1;
  if (severity > 3) severity = 3;
  if (severity < -1) severity = -1;   // -1 is "not stated"; nothing lower exists
  String note = server.hasArg("note") ? server.arg("note") : "";
  if (note.length() > 60) note = note.substring(0, 60);

  if (!queueObservation((uint8_t)node, label, severity, note)) {
    server.send(507, "application/json",
      "{\"ok\":false,\"error\":\"the observation queue is full; reconnect so the "
      "stored labels can upload\"}");
    return;
  }

  String j = "{\"ok\":true,\"queued\":" + String(observationsPending());
  j += ",\"node\":" + String(node);
  j += ",\"label\":\"" + jsonEscape(label) + "\"";
  j += ",\"clock\":" + String(networkTimeValid ? "true" : "false");
  j += "}";
  server.send(200, "application/json", j);
}

void handleConfig() {
  sendLocalApiHeaders();

  bool changed = false;
  String err;

  if (server.hasArg("freq")) {
    const long v = server.arg("freq").toInt();
    // Below ~10 Hz a 300 ms window holds too few cycles to fit; above 200 Hz
    // the ADS1115 cannot sample enough points per cycle to see the waveform.
    if (v < 10 || v > 200) err = "frequency must be 10..200 Hz";
    else { cfgDriveHz = (uint32_t)v; changed = true; }
  }
  if (!err.length() && server.hasArg("window")) {
    const long v = server.arg("window").toInt();
    if (v < 50 || v > 3000) err = "window must be 50..3000 ms";
    else { cfgFastWindowMs = (uint32_t)v; changed = true; }
  }
  bool     windowCoherent  = true;
  uint32_t windowRequestedMs = cfgFastWindowMs;
  const bool wantSnap = !(server.hasArg("snap") && server.arg("snap").toInt() == 0);
  if (!err.length() && server.hasArg("precise")) {
    const long v = server.arg("precise").toInt();
    if (v < 100 || v > 3000) err = "precise window must be 100..3000 ms";
    else { cfgPreciseWindowMs = (uint32_t)v; changed = true; }
  }
  if (!err.length() && server.hasArg("dwell")) {
    const long v = server.arg("dwell").toInt();
    if (v < 1 || v > 20) err = "dwell must be 1..20 readings";
    else { cfgDwell = (uint8_t)v; changed = true; }
  }
  if (!err.length() && server.hasArg("ntc_beta")) {
    const float v = server.arg("ntc_beta").toFloat();
    if (!(v > 1000.0f && v < 6000.0f)) err = "NTC beta must be 1000..6000";
    else { cfgNtcBeta = v; changed = true; }
  }
  if (!err.length() && server.hasArg("ntc_r0")) {
    const float v = server.arg("ntc_r0").toFloat();
    if (!(v > 100.0f && v < 1000000.0f)) err = "NTC R0 must be 100..1M ohm";
    else { cfgNtcR0 = v; changed = true; }
  }
  if (!err.length() && server.hasArg("ntc_series")) {
    const float v = server.arg("ntc_series").toFloat();
    if (!(v > 100.0f && v < 1000000.0f)) err = "series resistor must be 100..1M ohm";
    else { cfgNtcSeries = v; changed = true; }
  }
  bool waveChanged = false;
  if (!err.length() && server.hasArg("wave")) {
    const String w = server.arg("wave");
    const bool want = (w == "sine" || w == "1" || w == "sin");
    if (!(w == "sine" || w == "sin" || w == "1" ||
          w == "square" || w == "sq" || w == "0")) {
      err = "wave must be sine or square";
    } else if (want != cfgWaveSine) {
      cfgWaveSine = want; changed = true; waveChanged = true;
    }
  }
  if (!err.length() && server.hasArg("carrier")) {
    const long v = server.arg("carrier").toInt();
    // Below ~20 kHz the RC filter can no longer separate carrier from signal;
    // above ~300 kHz the LEDC duty resolution collapses to a few bits.
    if (v < 20000 || v > 300000) err = "carrier must be 20000..300000 Hz";
    else if ((uint32_t)v != cfgCarrierHz) {
      cfgCarrierHz = (uint32_t)v; changed = true; waveChanged = true;
    }
  }
  if (!err.length() && server.hasArg("temp_fitted")) {
    cfgTempSensorFitted = (server.arg("temp_fitted").toInt() != 0);
    changed = true;
  }
  if (!err.length() && server.hasArg("anchor_snap")) {
    const long v = server.arg("anchor_snap").toInt();
    cfgAnchorSnap = (v != 0);
    changed = true;
  }
  if (!err.length() && server.hasArg("ref_node")) {
    const long v = server.arg("ref_node").toInt();
    // -1 is the explicit "no reference channel" selection.
    if (v < -1 || v >= (long)MAX_PLANTS) err = "reference node out of range";
    else {
      const uint8_t next = (v < 0) ? DRIFT_REF_NONE : (uint8_t)v;
      // Moving the reference to a different channel invalidates the baseline:
      // it was the Vpp of a DIFFERENT resistor. Keeping it would apply a wild
      // correction to every plant.
      if (next != driftRefNode) { driftRefBaseVpp = 0.0f; driftGain = 1.0f; driftUpdates = 0; }
      driftRefNode = next;
      changed = true;
    }
  }
  if (!err.length() && server.hasArg("ref_ohms")) {
    const float v = server.arg("ref_ohms").toFloat();
    if (!(v > 0.0f && v < 1e7f)) err = "reference resistance must be 0..10 MOhm";
    else { driftRefOhms = v; changed = true; }
  }
  if (!err.length() && server.hasArg("temp_coeff")) {
    const float v = server.arg("temp_coeff").toFloat();
    if (!(v >= -0.1f && v <= 0.1f)) err = "temperature coefficient must be -0.1..0.1 per C";
    else { tempCoeffPerC = v; changed = true; }
  }
  if (!err.length() && server.hasArg("tz_min")) {
    const long v = server.arg("tz_min").toInt();
    // Only the diurnal window uses this. Timestamps stay UTC everywhere else,
    // so a wrong offset shifts the day boundary and nothing else.
    if (v < -720 || v > 840) err = "time zone offset must be -720..840 minutes";
    else { cfgTzOffsetMin = (int32_t)v; changed = true; }
  }
  if (!err.length() && server.hasArg("sweep_min")) {
    const long v = server.arg("sweep_min").toInt();
    if (v < 1 || v > 720) err = "sweep interval must be 1..720 minutes";
    else { cfgSweepMinutes = (uint16_t)v; changed = true; }
  }

  if (err.length()) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"" + jsonEscape(err) + "\"}");
    return;
  }

  if (changed) {
    // Whatever was asked for, integrate over whole cycles of the excitation
    // AND of the mains. Reported back below so the UI can show the snap.
    if (wantSnap) {
      cfgFastWindowMs    = coherentWindowMs(cfgDriveHz, cfgFastWindowMs, &windowCoherent);
      cfgPreciseWindowMs = coherentWindowMs(cfgDriveHz, cfgPreciseWindowMs, nullptr);
    } else {
      // Honour the request verbatim, but still report the truth about it:
      // coherent only if snapping would not have moved it.
      const uint32_t probe = coherentWindowMs(cfgDriveHz, cfgFastWindowMs, &windowCoherent);
      windowCoherent = windowCoherent && (probe == cfgFastWindowMs);
    }
    cohWindowMs = cfgFastWindowMs;
    saveManualConfig();
    // The transfer curve belongs to a frequency, so changing it invalidates
    // the stored calibration rather than quietly reinterpreting it.
    // A waveform change moves the fundamental amplitude by ~29 %, so it
    // invalidates the transfer curve for exactly the same reason a frequency
    // change does. Force a re-attach too, or the running drive would keep the
    // old waveform until the frequency happened to change.
    if (server.hasArg("freq") || waveChanged) {
      driveAttachedIdx  = 0xFF;
      driveAttachedFreq = 0;
      for (uint8_t n = 0; n < MAX_PLANTS; ++n) precisionAuditCurve(n);
    }
  }

  String j = "{\"ok\":true";
  j += ",\"window_coherent\":" + String(windowCoherent ? "true" : "false");
  j += ",\"window_snapped\":" + String(wantSnap ? "true" : "false");
  j += ",\"window_requested_ms\":" + String(windowRequestedMs);
  j += ",\"mains_cycles_50\":" + String(cfgFastWindowMs / 20.0f, 2);
  j += ",\"mains_cycles_60\":" + String(cfgFastWindowMs * 0.06f, 2);
  j += ",\"drive_cycles\":" + String(cfgFastWindowMs * cfgDriveHz / 1000.0f, 2);
  j += ",\"freq_hz\":" + String(cfgDriveHz);
  j += ",\"window_ms\":" + String(cfgFastWindowMs);
  j += ",\"precise_ms\":" + String(cfgPreciseWindowMs);
  j += ",\"dwell\":" + String(cfgDwell);
  j += ",\"anchor_snap\":" + String(cfgAnchorSnap ? 1 : 0);
  j += ",\"sweep_min\":" + String(cfgSweepMinutes);
  j += ",\"tz_min\":" + String(cfgTzOffsetMin);
  j += ",\"ntc_beta\":" + String(cfgNtcBeta, 0);
  j += ",\"ntc_r0\":" + String(cfgNtcR0, 0);
  j += ",\"ntc_series\":" + String(cfgNtcSeries, 0);
  j += ",\"wave\":\"" + String(cfgWaveSine ? "sine" : "square") + "\"";
  j += ",\"carrier_hz\":" + String(cfgCarrierHz);
  j += ",\"sine_active\":" + String(sineActive ? "true" : "false");
  j += ",\"sine_last_start_ok\":" + String(sineLastStartOk ? "true" : "false");
  j += ",\"sine_fail\":\"" + String(sineFailName(sineFail)) + "\"";
  j += ",\"sine_points\":" + String(sineLutN);
  j += ",\"sine_update_hz\":" + String(sineUpdateHz);
  j += ",\"sine_freq_err_ppm\":";
  j += isfinite(sineFreqErrPpm) ? String(sineFreqErrPpm, 1) : String("null");
  j += ",\"sine_carrier_bits_wanted\":" + String(ledcResolutionFor(cfgCarrierHz));
  j += ",\"sine_carrier_bits\":" + String(sineCarrierBits);
  {
    // What to build. The corner sits at the geometric mean of the highest
    // measurement frequency and the carrier, which is the placement that keeps
    // the most margin on both sides at once.
    uint32_t fMax = cfgDriveHz;
    for (uint8_t i = 0; i < SWEEP_FREQ_N; ++i)
      if (SWEEP_FREQS_HZ[i] > fMax) fMax = SWEEP_FREQS_HZ[i];
    const float fc = sqrtf((float)fMax * (float)cfgCarrierHz);
    const float rOhm = 1000.0f;
    const float cIdeal = 1.0f / (6.28318530718f * fc * rOhm);   // farads
    static const float e12[] = { 1e-9f, 2.2e-9f, 4.7e-9f, 10e-9f, 15e-9f,
                                 22e-9f, 33e-9f, 47e-9f, 68e-9f, 100e-9f,
                                 220e-9f, 470e-9f };
    float cPick = e12[0]; float bestD = 1e30f;
    for (uint8_t i = 0; i < sizeof(e12) / sizeof(e12[0]); ++i) {
      const float d = fabsf(logf(e12[i] / cIdeal));
      if (d < bestD) { bestD = d; cPick = e12[i]; }
    }
    const float fcReal = 1.0f / (6.28318530718f * rOhm * cPick);
    const float rc = (float)cfgCarrierHz / fcReal;
    const float attenDb = 20.0f * log10f(1.0f + 3.0f * rc + rc * rc);
    const float sigRatio = (float)fMax / fcReal;
    const float sigLossPct =
      (1.0f - 1.0f / sqrtf(1.0f + 3.0f * sigRatio * sigRatio +
                           powf(sigRatio, 4.0f))) * 100.0f;
    j += ",\"filter_r_ohm\":" + String(rOhm, 0);
    j += ",\"filter_c_nf\":" + String(cPick * 1e9f, 1);
    j += ",\"filter_fc_hz\":" + String(fcReal, 0);
    j += ",\"filter_carrier_atten_db\":" + String(attenDb, 1);
    j += ",\"filter_signal_loss_pct\":" + String(sigLossPct, 3);
  }
  j += ",\"temp_sensor_fitted\":" + String(cfgTempSensorFitted ? "true" : "false");
  j += ",\"temp_candidate_c\":";
  j += isfinite(currentNtcCandidateC) ? String(currentNtcCandidateC, 2) : String("null");
  j += ",\"temp_coeff\":" + String(tempCoeffPerC, 4);
  j += ",\"ref_node\":" + String(driftRefNode == DRIFT_REF_NONE ? -1 : (int)driftRefNode);
  j += ",\"ref_ohms\":" + String(driftRefOhms, 1);
  j += ",\"ref_base_vpp\":" + String(driftRefBaseVpp, 4);
  j += ",\"ref_base_window_ms\":" + String(driftRefBaseWindowMs);
  j += ",\"drift_active\":" + String(driftActive() ? "true" : "false");
  j += ",\"drift_window_ok\":" + String(driftWindowMatches() ? "true" : "false");
  j += ",\"drift_gain\":" + String(driftGain, 5);
  j += ",\"drift_pct\":" + String((driftGain - 1.0f) * 100.0f, 3);
  j += ",\"drift_updates\":" + String(driftUpdates);
  j += ",\"drift_rejected\":" + String(driftRefRejected ? "true" : "false");
  j += ",\"temperature_c\":";
  j += isfinite(currentTemperatureC) ? String(currentTemperatureC, 2) : String("null");
  j += ",\"temperature_source\":\"" + temperatureSource + "\"";
  j += ",\"warm_up\":"; j += warmUpNow() ? "true" : "false";
  j += ",\"uptime_ms\":" + String(millis());
  j += ",\"ntc_ohm\":";
  j += isfinite(currentNtcOhm) ? String(currentNtcOhm, 0) : String("null");
  j += ",\"ntc_raw\":" + String((int)currentNtcRaw);
  j += ",\"ntc_volts\":" + String(currentNtcRaw * (4.096f / 32768.0f), 3);
  j += ",\"changed\":" + String(changed ? "true" : "false");
  j += ",\"sweep_freqs\":[";
  for (uint8_t i = 0; i < SWEEP_FREQ_N; ++i) { if (i) j += ','; j += String(SWEEP_FREQS_HZ[i]); }
  j += "]}";
  server.send(200, "application/json", j);
}

void handleGetPrecisionCal() {
  sendLocalApiHeaders();
  int requestedNode = server.hasArg("node") ? server.arg("node").toInt() : (int)activePlantIndex;
  if (requestedNode < 0 || requestedNode >= numActivePlants) requestedNode = activePlantIndex;
  const uint8_t selectedNode = (uint8_t)requestedNode;

  precisionAuditCurve(selectedNode);
  String json = "{\"test_frequency_hz\":" + String(cfgDriveHz) + ",\"version\":" + String(precisionCalibrationVersion) + ",\"selected_node\":" + String(selectedNode);
  json += ",\"usable_points\":" + String(precisionUsableCount[selectedNode]);
  json += ",\"range_min_ohm\":" + String(precisionResolvableMinOhm[selectedNode], 1);
  json += ",\"range_max_ohm\":" + String(precisionResolvableMaxOhm[selectedNode], 1);
  json += ",\"points\":[";
  for (uint8_t i = 0; i < PRECISION_POINTS; i++) {
    if (i) json += ",";
    json += "{\"ohms\":" + String(precisionOhms[i], 1) + ",\"vpp_mv\":" + String(precisionVppMv[selectedNode][i], 3);
    json += ",\"usable\":"; json += precisionPointUsable[selectedNode][i] ? "true" : "false";
    json += "}";
  }
  json += "],\"nodes\":[";
  for (uint8_t n = 0; n < numActivePlants; n++) {
    if (n) json += ",";
    json += "{\"node\":" + String(n) + ",\"ready\":" + String(precisionCalibrationReady(n) ? "true" : "false") + ",\"calibrated\":" + String(precisionPartialCalibrationValid(n) ? "true" : "false") + ",\"count\":" + String(precisionCalibrationCount[n]) + ",\"noise_mv\":" + String(precisionNoiseMv[n], 3) + ",\"quality_pct\":" + String(precisionQuality[n], 1) + ",\"gain\":" + String(precisionGainIndex[n]) + ",\"points\":[";
    for (uint8_t i = 0; i < PRECISION_POINTS; i++) {
      if (i) json += ",";
      json += String(precisionVppMv[n][i], 3);
    }
    json += "]}";
  }
  json += "]}";
  server.send(200, "application/json", json);
}

// Render a resistance the way a person would say it.
static String ohmLabel(float r) {
  if (r >= 1000000.0f) return String(r / 1000000.0f, 2) + " MOhm";
  if (r >= 1000.0f)    return String(r / 1000.0f, 2) + " kOhm";
  return String(r, 0) + " Ohm";
}

void handleCapturePrecisionCal() {
  if (!server.hasArg("node") || !server.hasArg("ohms")) {
    server.send(400, "application/json",
      "{\"ok\":false,\"error\":\"node and ohms are required\"}");
    return;
  }

  const int node = server.arg("node").toInt();
  const float ohms = server.arg("ohms").toFloat();

  if (node < 0 || node >= numActivePlants) {
    server.send(400, "application/json",
      "{\"ok\":false,\"error\":\"invalid node\"}");
    return;
  }

  int point = -1;
  for (uint8_t i = 0; i < PRECISION_POINTS; ++i) {
    if (fabsf(precisionOhms[i] - ohms) < 0.01f) {
      point = i;
      break;
    }
  }

  if (point < 0) {
    server.send(400, "application/json",
      "{\"ok\":false,\"error\":\"unsupported reference resistor\"}");
    return;
  }

  // The measurement task now holds measurementMutex for its entire drive + ADC
  // measurement transaction. Taking the same mutex here makes calibration
  // mutually exclusive with normal measurement and prevents concurrent LEDC
  // pin/ADC state changes.
  if (!hwAcquire(3000)) {
    String e = "{\"ok\":false,\"error\":\"the acquisition task did not release the hardware within 3 s";
    e += " (waiters "; e += String((int)hwWaiters);
    e += ", held ";    e += String(hwHeldSinceMs ? (millis() - hwHeldSinceMs) : 0UL);
    e += " ms).\"}";
    server.send(503, "application/json", e);
    return;
  }

  const uint8_t previousNode = activePlantIndex;
  precisionCalibrationInProgress = true;
  activePlantIndex = (uint8_t)node;

  // Capture defines the calibration curve every later reading is resolved
  // against, so it uses the long window regardless of what the live loop is on.
  PreciseWindow _pw;
  const uint8_t CAPTURE_OBS = PRECISION_CAPTURE_OBS;
  float vpp[CAPTURE_OBS] = {};
  float noise[CAPTURE_OBS] = {};
  float quality[CAPTURE_OBS] = {};
  uint8_t good = 0;

  disableAllDrives();
  vTaskDelay(pdMS_TO_TICKS(60));

  for (uint8_t r = 0; r < CAPTURE_OBS; ++r) {
    vpp[r] = measurePrecisionVpp((uint8_t)node, noise[r], quality[r]);

    const float noiseRatio = (isfinite(vpp[r]) && vpp[r] > 0.001f && isfinite(noise[r]))
      ? (noise[r] / vpp[r])
      : 999.0f;

    if (isfinite(vpp[r]) &&
        vpp[r] >= PRECISION_MIN_VPP_MV &&
        isfinite(noise[r]) &&
        isfinite(quality[r]) &&
        noiseRatio <= PRECISION_MAX_NOISE_RATIO) {
      ++good;
    }

    taskYIELD();
    vTaskDelay(pdMS_TO_TICKS(15));
  }

  disableAllDrives();
  activePlantIndex = previousNode;
  precisionCalibrationInProgress = false;
  lastDrivenChannel = 0xFF;   // force a settle before the next live reading
  hwRelease();

  // A dead excitation generator produces a plausible-looking but entirely
  // meaningless set of observations. Refuse to fold them into a curve.
  if (!driveAttachOk) {
    server.send(503, "application/json",
      "{\"ok\":false,\"error\":\"the excitation generator did not start, so nothing was driven "
      "into the probe. Run the front-end signal check.\"}");
    return;
  }

  if (good < 3) {
    // Report what was actually seen. A bare "capture failed" tells the operator
    // nothing about WHICH way it failed, and the two causes need opposite
    // fixes: a tiny signal is a wiring/gain problem, while a large but noisy
    // signal is a contact/shielding problem.
    float obs[PRECISION_CAPTURE_OBS];
    float obn[PRECISION_CAPTURE_OBS];
    uint8_t m = 0;
    for (uint8_t i = 0; i < CAPTURE_OBS; ++i) {
      if (isfinite(vpp[i])) { obs[m] = vpp[i]; obn[m] = isfinite(noise[i]) ? noise[i] : 0.0f; m++; }
    }
    float medV = 0.0f, medN = 0.0f;
    if (m) { sortFloatArray(obs, m); sortFloatArray(obn, m);
             medV = medianFloat(obs, m); medN = medianFloat(obn, m); }
    const float ratio = (medV > 0.001f) ? (medN / medV) : 999.0f;

    String hint;
    if (medV < 5.0f) {
      hint = "Signal is only " + String(medV, 3) + " mV. A connected reference through the "
             "Rref divider should give hundreds of mV. The excitation is almost certainly not "
             "reaching the amplifier: check that Rref bridges the drive pin to Probe A, that "
             "both AD620 inputs have their bias resistor to AGND, and that AD620 pin 5 (REF) "
             "sits on the buffered mid-rail rather than floating.";
    } else if (ratio > PRECISION_MAX_NOISE_RATIO) {
      hint = "Signal is " + String(medV, 2) + " mV but noise is " + String(medN, 3) +
             " mV (" + String(ratio * 100.0f, 0) + "% of signal, limit " +
             String(PRECISION_MAX_NOISE_RATIO * 100.0f, 0) + "%). The path works but is unstable: "
             "shorten and twist the probe leads, keep the resistor and clips still, and move "
             "away from mains wiring.";
    } else {
      hint = "Readings were inconsistent between repeats. Keep everything still and retry.";
    }

    String j = "{\"ok\":false,\"error\":\"No stable reference waveform was captured.\"";
    j += ",\"hint\":\"" + jsonEscape(hint) + "\"";
    j += ",\"vpp_mv\":" + String(medV, 4);
    j += ",\"noise_mv\":" + String(medN, 4);
    j += ",\"noise_ratio_pct\":" + String(ratio * 100.0f, 1);
    j += ",\"good_observations\":" + String(good);
    j += ",\"needed\":3}";
    server.send(422, "application/json", j);
    return;
  }

  float goodVpp[CAPTURE_OBS] = {};
  float goodNoise[CAPTURE_OBS] = {};
  float goodQuality[CAPTURE_OBS] = {};
  uint8_t n = 0;

  for (uint8_t i = 0; i < CAPTURE_OBS; ++i) {
    const float noiseRatio = (isfinite(vpp[i]) && vpp[i] > 0.001f && isfinite(noise[i]))
      ? (noise[i] / vpp[i])
      : 999.0f;
    if (isfinite(vpp[i]) &&
        vpp[i] >= PRECISION_MIN_VPP_MV &&
        isfinite(noise[i]) &&
        isfinite(quality[i]) &&
        noiseRatio <= PRECISION_MAX_NOISE_RATIO) {
      goodVpp[n] = vpp[i];
      goodNoise[n] = noise[i];
      goodQuality[n] = quality[i];
      ++n;
    }
  }

  sortFloatArray(goodVpp, n);
  sortFloatArray(goodNoise, n);
  sortFloatArray(goodQuality, n);

  const float finalVpp = medianFloat(goodVpp, n);
  const float finalNoise = medianFloat(goodNoise, n);
  const float finalQuality = medianFloat(goodQuality, n);
  const float repeatMin = goodVpp[0];
  const float repeatMax = goodVpp[n - 1];
  const float repeatSpreadPct =
    finalVpp > 0.001f ? ((repeatMax - repeatMin) / finalVpp) * 100.0f : 100.0f;

  if (!isfinite(repeatSpreadPct) || repeatSpreadPct > PRECISION_MAX_CAPTURE_SPREAD_PCT) {
    server.send(422, "application/json",
      "{\"ok\":false,\"error\":\"Reference VPP repeatability is too poor. Keep the resistor, clips and probe contacts still, shorten the wiring, and capture again.\"}");
    return;
  }

  // Refuse a point the front end cannot actually distinguish.
  //
  // A calibration curve only works if voltage increases with resistance. When
  // two references land within the measurement's own uncertainty of each
  // other, the inverse map is ambiguous and the resolver will snap a reading
  // to whichever anchor happens to be nearest -- which is how a 10 k probe
  // came back as 330 ohm. Better to refuse the point and say why.
  {
    const float sigma = max(finalNoise, 0.05f);
    for (uint8_t q = 0; q < PRECISION_POINTS; ++q) {
      if (q == (uint8_t)point) continue;
      const float vq = precisionVppMv[node][q];
      if (!(vq >= PRECISION_MIN_VPP_MV)) continue;

      const bool rHigher = precisionOhms[point] > precisionOhms[q];
      const float dv = finalVpp - vq;

      // Same voltage as a different resistor: not resolvable.
      if (fabsf(dv) < 4.0f * sigma) {
        String e = "{\"ok\":false,\"error\":\"This reference reads ";
        e += String(finalVpp, 2);
        e += " mV, which is only ";
        e += String(fabsf(dv), 2);
        e += " mV away from the ";
        e += ohmLabel(precisionOhms[q]);
        e += " point at ";
        e += String(vq, 2);
        e += " mV. The measurement uncertainty is about ";
        e += String(sigma, 2);
        e += " mV, so the device cannot tell these two resistances apart and "
             "storing both would make readings ambiguous. This part of the range "
             "is below what the analog front end can resolve.\",\"code\":\"indistinguishable\"}";
        server.send(422, "application/json", e);
        return;
      }
      // Voltage went the wrong way relative to another stored point.
      if ((rHigher && dv < 0.0f) || (!rHigher && dv > 0.0f)) {
        String e = "{\"ok\":false,\"error\":\"This reference reads ";
        e += String(finalVpp, 2);
        e += " mV but the ";
        e += ohmLabel(precisionOhms[q]);
        e += " point reads ";
        e += String(vq, 2);
        e += " mV. Voltage must rise with resistance; here it goes backwards, so "
             "one of the two is wrong. Check the probe contact and re-capture "
             "both. If it repeats, this resistance is outside the range this "
             "front end can measure.\",\"code\":\"non_monotonic\"}";
        server.send(422, "application/json", e);
        return;
      }
    }
  }

  precisionVppMv[node][point] = finalVpp;
  precisionNoiseMv[node] = finalNoise;
  precisionQuality[node] = finalQuality;

  savePrecisionCalibrationPoint((uint8_t)node, (uint8_t)point, finalVpp);
  precisionAuditCurve((uint8_t)node);

  const bool ready = precisionCalibrationReady((uint8_t)node);
  const bool warning =
    finalQuality < 60.0f ||
    finalNoise > max(0.20f, finalVpp * 0.20f);

  String json = "{\"ok\":true";
  json += ",\"node\":" + String(node);
  json += ",\"ohms\":" + String(precisionOhms[point], 1);
  json += ",\"vpp_mv\":" + String(finalVpp, 3);
  json += ",\"noise_mv\":" + String(finalNoise, 3);
  json += ",\"quality_pct\":" + String(finalQuality, 1);
  json += ",\"spread_pct\":" + String(repeatSpreadPct, 2);
  json += ",\"ready\":" + String(ready ? "true" : "false");
  json += ",\"warning\":" + String(warning ? "true" : "false");
  // Transfer-function fit quality. This is the number that tells you whether
  // the calibration set is good enough to trust UNCALIBRATED resistances:
  // "model_rms_pct" is roughly how far off a reading between anchors will be.
  json += ",\"model\":\"" + String(precisionModelName(precisionModelKind[node])) + "\"";
  json += ",\"model_points\":" + String(precisionModelPoints[node]);
  json += ",\"model_rms_pct\":";
  json += isfinite(precisionModelRmsPct[node]) ? String(precisionModelRmsPct[node], 2) : String("null");
  json += "}";

  server.send(200, "application/json", json);
}

void handleClearPrecisionCal() {
  int node = server.hasArg("node") ? server.arg("node").toInt() : -1;
  if (node < 0 || node >= numActivePlants) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"invalid node\"}");
    return;
  }
  // Without the lock nothing is erased, and answering "ok" would leave the
  // operator believing a curve is gone that comes straight back on reboot.
  if (!nvsLock()) {
    sendLocalApiHeaders();
    server.send(503, "application/json",
      "{\"ok\":false,\"error\":\"storage busy; nothing was cleared, try again\"}");
    return;
  }
  prefs.begin("prcal", false);
  prefs.putUInt("version", precisionCalibrationVersion);
  for (uint8_t i = 0; i < PRECISION_POINTS; i++) {
    char key[8];
    snprintf(key, sizeof(key), "n%u_%u", node, i);
    prefs.remove(key);
    precisionVppMv[node][i] = 0.0f;
  }
  prefs.end();
  nvsUnlock();
  precisionFilteredZ[node] = 0.0f;
  precisionLastVpp[node] = 0.0f;
  precisionNoiseMv[node] = 0.0f;
  precisionQuality[node] = 0.0f;

  // Clearing the anchors without clearing the FITTED MODEL left the device
  // resolving resistances from a curve the operator had just deleted:
  // precisionModelUsable() still returned true, so /data kept quoting numbers
  // with no calibration behind them. Refit against the now-empty set, which
  // resets the model to PMODEL_NONE, and drop the smoothing history so the
  // next reading is not blended with pre-clear values.
  precisionAuditCurve((uint8_t)node);
  precisionFitModel((uint8_t)node);
  precisionUpdateCalibrationCount((uint8_t)node);
  precisionResetRHistory((uint8_t)node);
  precisionLastMatchedOhms[node] = 0.0f;
  precisionLastMatchErrorPct[node] = NAN;
  precisionResolveMethod[node] = "reject";

  sendLocalApiHeaders();
  server.send(200, "application/json", "{\"ok\":true}");
}


void handleDownloadFlashLog() {
  File f = LittleFS.exists("/plantae_log.csv")
    ? LittleFS.open("/plantae_log.csv", "r")
    : File();
  if (f) {
    server.sendHeader("Content-Disposition", "attachment; filename=plantae_farm_log.csv");
    server.streamFile(f, "text/csv");
    f.close();
  } else {
    sendLocalApiHeaders();
    server.send(404, "text/plain", "No log found on device.");
  }
}

void handleClearFlashLog() { 
  LittleFS.remove("/plantae_log.csv"); 
  File f = LittleFS.open("/plantae_log.csv", FILE_WRITE);
  if (f) {
    f.println("Uptime_Sec,Probe_Index,Plant_Thirst_Ohm,Sigma_Pct,Resolve_Method,Soil_Wetness_Pct,Quality_Pct,Contact_Pct,Electrode_Drift_Pct,Anomaly_Score");
    f.close();
  }
  sendLocalApiHeaders();
  server.send(200, "text/plain", "OK"); 
}

float safeFloat(float val) {
  if (isnan(val) || isinf(val)) return 0.0f;
  return val;
}

// Bio-impedance model and on-device learning. Defined after the sweep engine,
// but /data is built earlier in the file.

void handleData() {
  sendLocalApiHeaders();
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate, max-age=0");
  server.sendHeader("Pragma", "no-cache");

  PlantChannel snap[MAX_PLANTS];
  uint32_t seq[MAX_PLANTS] = {};
  uint32_t durationMs[MAX_PLANTS] = {};
  uint32_t lastMs[MAX_PLANTS] = {};
  int16_t rawCounts[MAX_PLANTS] = {};
  float lowMv[MAX_PLANTS] = {};
  float highMv[MAX_PLANTS] = {};
  float signalMv[MAX_PLANTS] = {};
  time_t epochs[MAX_PLANTS] = {};
  int soil = 0;
  uint8_t count = min<uint8_t>(numActivePlants, MAX_PLANTS);

  if (measurementMutex && xSemaphoreTake(measurementMutex, pdMS_TO_TICKS(MEASUREMENT_SNAPSHOT_WAIT_MS)) != pdTRUE) {
    server.send(503, "application/json", "{\"ok\":false,\"error\":\"measurement busy\"}");
    return;
  }
  memcpy(snap, plants, sizeof(snap));
  soil = currentSoilPercent;
  for (uint8_t i = 0; i < count; ++i) {
    seq[i] = precisionMeasurementSequence[i];
    durationMs[i] = precisionLastDurationMs[i];
    lastMs[i] = precisionLastMeasureWallMs[i];
    rawCounts[i] = precisionLastRawVppCounts[i];
    lowMv[i] = precisionLastLowMv[i];
    highMv[i] = precisionLastHighMv[i];
    signalMv[i] = precisionLastSignalMv[i];
    epochs[i] = lastMeasurementEpoch[i];
  }
  if (measurementMutex) xSemaphoreGive(measurementMutex);

  // -1 means "no probe detected". Sending it as a number made the portal print
  // "-1 %"; the field is nullable on purpose so the UI can show an em dash.
  const String soilJson = (soil >= 0) ? String(soil) : String("null");

  String json = "{\"ok\":true,\"ads_connected\":" + String(adsConnected ? "true" : "false") +
                ",\"soil\":" + soilJson +
                ",\"soil_raw\":" + String(currentSoilRaw) +
                ",\"soil_spread\":" + String(currentSoilSpread) +
                ",\"soil_present\":" + String(soilSensorPresent ? "true" : "false") +
                ",\"precision_mode\":1,\"test_frequency_hz\":" + String(cfgDriveHz) +
                ",\"drift_ref_node\":" + String(driftRefNode == DRIFT_REF_NONE ? -1 : (int)driftRefNode) +
                ",\"drift_gain\":" + String(driftGain, 5) +
                ",\"drift_pct\":" + String((driftGain - 1.0f) * 100.0f, 3) +
                ",\"drift_active\":" + String(driftActive() ? "true" : "false") +
                ",\"server_uptime_ms\":" + String(millis()) + ",\"nodes\":[";
  json.reserve(7000);

  for (uint8_t i = 0; i < count; ++i) {
    if (i) json += ',';
    const float z = snap[i].filteredZ;
    const float vpp = snap[i].vpp;
    const bool hasVpp = isfinite(vpp) && vpp > 0.0f;
    const bool hasZ = isfinite(z) && (z > 0.0f || z == -2.0f || z == -3.0f || z == -4.0f);
    const bool ageKnown = epochs[i] > 1700000000;
    const uint64_t nowEpoch = ageKnown ? (uint64_t)time(nullptr) : 0ULL;
    uint64_t ageMs = lastMs[i] > 0 && millis() >= lastMs[i]
      ? (uint64_t)(millis() - lastMs[i])
      : (ageKnown && nowEpoch >= (uint64_t)epochs[i] ? (nowEpoch - (uint64_t)epochs[i]) * 1000ULL : 0ULL);

    json += "{\"node\":" + String(i + 1);
    json += ",\"name\":\"" + jsonEscape(String(snap[i].name)) + "\"";
    json += ",\"gpio\":" + String(snap[i].gpio);
    json += ",\"z\":" + String(hasZ ? z : -1.0f, 3);
    json += ",\"raw_z\":" + String(isfinite(snap[i].rawZ) ? snap[i].rawZ : -1.0f, 3);
    json += ",\"matched_reference_ohms\":" + String(precisionLastMatchedOhms[i], 1);
    json += ",\"reference_match_error_pct\":" + String(isfinite(precisionLastMatchErrorPct[i]) ? precisionLastMatchErrorPct[i] : -1.0f, 3);
    json += ",\"vpp\":" + String(hasVpp ? vpp : 0.0f, 3);
    json += ",\"vpp_display\":" + String(dispValue[i][DISP_MV] > 0.0f ? dispValue[i][DISP_MV] : vpp, 3);
    json += ",\"z_display\":" + String(dispValue[i][DISP_Z] > 0.0f ? dispValue[i][DISP_Z] : z, 1);
    // Marked estimate for a reading the calibration curve will not resolve.
    //
    // The curve refuses anything outside the span it was captured over, which
    // is right for LOGGING -- an extrapolated number must never reach the
    // journal, the cloud or the anomaly score. But a blank readout tells the
    // operator nothing, and they cannot tell a dead probe from a resistor that
    // is merely out of range. So the fitted model is offered separately and
    // clearly labelled, for DISPLAY only. Nothing downstream reads this field.
    // How this value was resolved: "anchor" means it was replaced by a stored
    // calibration reference, "interp"/"model" mean it was computed, "reject"
    // means refused. The dashboard needs this to distinguish a measurement
    // from a snap -- matched_reference_ohms only reports the NEAREST
    // reference and is set even when no snap occurred.
    json += ",\"resolve_method\":\"" + String(precisionResolveMethod[i] ? precisionResolveMethod[i] : "") + "\"";
    json += ",\"z_estimate\":";
    {
      float est = -1.0f;
      if (!(hasZ && z > 0.0f) && hasVpp && precisionModelUsable(i))
        est = precisionModelPredictR(i, vpp);
      json += (isfinite(est) && est > 0.0f) ? String(est, 1) : String("null");
    }
    // Membrane capacitance and phase. These were hardcoded null, so even a
    // successful extraction could never reach the dashboard. They are real
    // now, and still null when genuinely unavailable -- the fixture has to
    // be characterised before an absolute |Z| exists to fit.
    json += ",\"cm\":";
    json += (isfinite(tissueCnF[i]) && tissueCnF[i] > 0.0f) ? String(tissueCnF[i], 3) : String("null");
    json += ",\"cm_phase\":";
    json += (isfinite(tissueCnFPhase[i]) && tissueCnFPhase[i] > 0.0f) ? String(tissueCnFPhase[i], 3) : String("null");
    json += ",\"cm_agree_pct\":";
    json += isfinite(tissueAgreePct[i]) ? String(tissueAgreePct[i], 1) : String("null");
    json += ",\"cm_fit_r2\":";
    json += isfinite(tissueFitR2[i]) ? String(tissueFitR2[i], 4) : String("null");
    json += ",\"tissue_r\":";
    json += (isfinite(tissueR[i]) && tissueR[i] > 0.0f) ? String(tissueR[i], 1) : String("null");
    json += ",\"phase\":";
    json += isfinite(tissuePhaseDeg[i]) ? String(tissuePhaseDeg[i], 2) : String("null");
    json += ",\"fixture_ready\":" + String(fixtureSolved[i] ? "true" : "false");
    json += ",\"sweep_age_ms\":" + String(tissueAtMs[i] ? (millis() - tissueAtMs[i]) : 0UL);
    json += ",\"z_low\":";
    json += (isfinite(dispersionLowZ[i]) && dispersionLowZ[i] > 0.0f) ? String(dispersionLowZ[i], 1) : String("null");
    json += ",\"z_high\":";
    json += (isfinite(dispersionHighZ[i]) && dispersionHighZ[i] > 0.0f) ? String(dispersionHighZ[i], 1) : String("null");
    json += ",\"z200\":null,\"z5k\":null,\"z50k\":null";
    json += ",\"quality_pct\":" + String(isfinite(snap[i].measurementQuality) ? snap[i].measurementQuality : 0.0f, 1);
    json += ",\"noise_mv\":" + String(isfinite(snap[i].measurementNoiseMv) ? snap[i].measurementNoiseMv : 0.0f, 3);
    json += ",\"robust_vpp_counts\":" + String((int)rawCounts[i]);
    json += ",\"low_mv\":" + String(lowMv[i], 3);
    json += ",\"high_mv\":" + String(highMv[i], 3);
    json += ",\"signal_mv\":" + String(signalMv[i], 3);
    json += ",\"sequence\":" + String(seq[i]);
    json += ",\"measure_duration_ms\":" + String(durationMs[i]);
    json += ",\"age_ms\":" + String((unsigned long)min<uint64_t>(ageMs, 4294967295ULL));
    json += ",\"measured_at\":";
    if (ageKnown) json += "\"" + isoUtcFromEpoch(epochs[i]) + "\""; else json += "null";
    json += ",\"calibrated\":" + String(precisionPartialCalibrationValid(i) ? "true" : "false");
    json += ",\"calibration_ready\":" + String(precisionCalibrationReady(i) ? "true" : "false");
    json += ",\"calibration_points\":" + String(precisionCalibrationCount[i]);
    json += ",\"baseline_ohm\":";
    json += (baselineZ[i] > 0.0f) ? String(baselineZ[i], 1) : String("null");
    json += ",\"baseline_samples\":" + String(baselineCount[i]);
    json += ",\"stress_pct\":";
    json += stressJson(i);
    json += ",\"diurnal_amp_pct\":";
    json += (diurnalAmpPct[i] > 0.0f) ? String(diurnalAmpPct[i], 2) : String("null");
    json += plantTrendsJson(i);
    json += ",\"gain_index\":" + String(precisionGainIndex[i]);
    json += ",\"calc\":" + String(snap[i].isCalculating ? "true" : "false");
    // --- bio-impedance model + on-device learning ---
    json += ",\"tissue_r_ohm\":";
    json += isfinite(tissueR[i]) ? String(tissueR[i], 1) : String("null");
    json += ",\"tissue_c_nf\":";
    json += isfinite(tissueCnF[i]) ? String(tissueCnF[i], 3) : String("null");
    json += ",\"tissue_c_nf_phase\":";
    json += isfinite(tissueCnFPhase[i]) ? String(tissueCnFPhase[i], 3) : String("null");
    json += ",\"tissue_phase_deg\":";
    json += isfinite(tissuePhaseDeg[i]) ? String(tissuePhaseDeg[i], 2) : String("null");
    json += ",\"dispersion_ratio\":";
    json += (dispersionLowZ[i] > 0.0f && dispersionHighZ[i] > 0.0f)
              ? String(dispersionLowZ[i] / dispersionHighZ[i], 4) : String("null");
    json += ",\"rc_fit_r2\":";
    json += isfinite(tissueFitR2[i]) ? String(tissueFitR2[i], 4) : String("null");
    json += ",\"novelty\":";
    json += noveltyJson(i);
    json += ",\"ml_samples\":" + String(mlSamples[i]);
    json += ",\"ml_ready\":" + String(mlSamples[i] >= ML_MIN_LEARN ? "true" : "false");
    json += ",\"diagnosis\":\"" + String(dxName(plantDx[i])) + "\"";
    json += ",\"diagnosis_conf\":" + String(plantDxConf[i], 1);
    json += ",\"diagnosis_text\":\"" + jsonEscape(String(dxExplain(plantDx[i]))) + "\"";
    json += "}";
  }
  json += "]}";
  server.send(200, "application/json", json);
}

void handleLiveData() {
  sendLocalApiHeaders();
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate, max-age=0");
  server.sendHeader("Pragma", "no-cache");

  PlantChannel snap[MAX_PLANTS];
  uint32_t seq[MAX_PLANTS] = {};
  uint32_t lastMs[MAX_PLANTS] = {};
  int16_t rawCounts[MAX_PLANTS] = {};
  float lowMv[MAX_PLANTS] = {};
  float highMv[MAX_PLANTS] = {};
  float signalMv[MAX_PLANTS] = {};
  uint8_t count = min<uint8_t>(numActivePlants, MAX_PLANTS);
  int soil = 0;

  if (measurementMutex && xSemaphoreTake(measurementMutex, pdMS_TO_TICKS(MEASUREMENT_SNAPSHOT_WAIT_MS)) != pdTRUE) {
    server.send(503, "application/json", "{\"ok\":false,\"error\":\"measurement snapshot busy\"}");
    return;
  }

  memcpy(snap, plants, sizeof(snap));
  soil = currentSoilPercent;
  for (uint8_t i = 0; i < count; ++i) {
    seq[i] = precisionMeasurementSequence[i];
    lastMs[i] = precisionLastMeasureWallMs[i];
    rawCounts[i] = precisionLastRawVppCounts[i];
    lowMv[i] = precisionLastLowMv[i];
    highMv[i] = precisionLastHighMv[i];
    signalMv[i] = precisionLastSignalMv[i];
  }
  if (measurementMutex) xSemaphoreGive(measurementMutex);

  String json = "{\"ok\":true";
  json += ",\"ads_connected\":" + String(adsConnected ? "true" : "false");
  json += ",\"soil\":" + ((soil >= 0) ? String(soil) : String("null"));
  json += ",\"air_sensor\":" + String(sht41Present ? "\"sht41\"" : "null");
  json += ",\"air_temp_c\":" + (sht41Present && isfinite(airTempC) ? String(airTempC, 2) : String("null"));
  json += ",\"air_rh_pct\":" + (sht41Present && isfinite(airRhPct) ? String(airRhPct, 1) : String("null"));
  {
    // Vapour pressure deficit of the air, from the sensor's own two numbers
    // (Tetens saturation pressure). Not a leaf VPD: that needs leaf temperature.
    float vpd = NAN;
    if (sht41Present && isfinite(airTempC) && isfinite(airRhPct)) {
      const float es = 0.6108f * expf(17.27f * airTempC / (airTempC + 237.3f));
      vpd = es * (1.0f - airRhPct / 100.0f);
    }
    json += ",\"air_vpd_kpa\":" + (isfinite(vpd) ? String(vpd, 2) : String("null"));
  }
  json += ",\"test_frequency_hz\":" + String(cfgDriveHz);
  json += ",\"drift_ref_node\":" + String(driftRefNode == DRIFT_REF_NONE ? -1 : (int)driftRefNode);
  json += ",\"drift_gain\":" + String(driftGain, 5);
  json += ",\"drift_pct\":" + String((driftGain - 1.0f) * 100.0f, 3);
  json += ",\"drift_active\":" + String(driftActive() ? "true" : "false");
  json += ",\"warm_up\":" + String(warmUpNow() ? "true" : "false");
  json += ",\"telemetry_state\":\"" + String(telemetryStateName(telemetryState)) + "\"";
  json += ",\"telemetry_nodata_cycles\":" + String(telemetryNoDataCycles);
  json += ",\"electrode_dc\":" + String(deviceStatusCode == "electrode_dc" ? "true" : "false");
  json += ",\"afe_offset_mv\":" + (isfinite(deviceAfeOffsetMv) ? String(deviceAfeOffsetMv, 0) : String("null"));
  json += ",\"telemetry_idle_s\":" +
          String(lastTelemetrySuccessAt == 0 ? -1L
                 : (long)((millis() - lastTelemetrySuccessAt) / 1000UL));
  json += ",\"warmup_remaining_ms\":" + String(
            warmUpNow() ? (uint32_t)(WARMUP_SETTLE_MS - millis()) : 0UL);
  json += ",\"server_uptime_ms\":" + String(millis());
  json += ",\"nodes\":[";

  for (uint8_t i = 0; i < count; ++i) {
    if (i) json += ',';
    const float z = snap[i].filteredZ;
    const float vpp = snap[i].vpp;
    const bool hasVpp = isfinite(vpp) && vpp > 0.0f;
    const bool hasZ = isfinite(z) && (z > 0.0f || z == -2.0f || z == -3.0f || z == -4.0f);
    const uint32_t ageMs = lastMs[i] > 0 ? (uint32_t)(millis() - lastMs[i]) : 0;

    json += "{\"node\":" + String(i + 1);
    json += ",\"name\":\"" + jsonEscape(String(snap[i].name)) + "\"";
    json += ",\"gpio\":" + String(snap[i].gpio);
    json += ",\"z\":" + String(hasZ ? z : -1.0f, 3);
    json += ",\"raw_z\":" + String(isfinite(snap[i].rawZ) ? snap[i].rawZ : -1.0f, 3);
    json += ",\"matched_reference_ohms\":" + String(precisionLastMatchedOhms[i], 1);
    json += ",\"reference_match_error_pct\":" + String(isfinite(precisionLastMatchErrorPct[i]) ? precisionLastMatchErrorPct[i] : -1.0f, 3);
    json += ",\"vpp\":" + String(hasVpp ? vpp : 0.0f, 3);
    json += ",\"vpp_display\":" + String(dispValue[i][DISP_MV] > 0.0f ? dispValue[i][DISP_MV] : vpp, 3);
    json += ",\"z_display\":" + String(dispValue[i][DISP_Z] > 0.0f ? dispValue[i][DISP_Z] : z, 1);
    // Marked estimate for a reading the calibration curve will not resolve.
    //
    // The curve refuses anything outside the span it was captured over, which
    // is right for LOGGING -- an extrapolated number must never reach the
    // journal, the cloud or the anomaly score. But a blank readout tells the
    // operator nothing, and they cannot tell a dead probe from a resistor that
    // is merely out of range. So the fitted model is offered separately and
    // clearly labelled, for DISPLAY only. Nothing downstream reads this field.
    // How this value was resolved: "anchor" means it was replaced by a stored
    // calibration reference, "interp"/"model" mean it was computed, "reject"
    // means refused. The dashboard needs this to distinguish a measurement
    // from a snap -- matched_reference_ohms only reports the NEAREST
    // reference and is set even when no snap occurred.
    json += ",\"resolve_method\":\"" + String(precisionResolveMethod[i] ? precisionResolveMethod[i] : "") + "\"";
    json += ",\"z_estimate\":";
    {
      float est = -1.0f;
      if (!(hasZ && z > 0.0f) && hasVpp && precisionModelUsable(i))
        est = precisionModelPredictR(i, vpp);
      json += (isfinite(est) && est > 0.0f) ? String(est, 1) : String("null");
    }
    // A refused reading is refused for one of two very different reasons: the
    // signal is larger than the largest calibration point (resistance above
    // the span, which is also exactly what open probes look like) or smaller
    // than the smallest (below the span, or the probes are shorted). A bare
    // dash hides which, and "nothing is shown" is all the operator can report.
    // No resistance is invented here: only the side, and the span's two ends.
    {
      float vLo = 0.0f, vHi = 0.0f;
      for (uint8_t k = 0; k < PRECISION_POINTS; ++k) {
        const float v = precisionVppMv[i][k];
        if (!(v >= PRECISION_MIN_VPP_MV)) continue;
        if (vLo == 0.0f || v < vLo) vLo = v;
        if (v > vHi) vHi = v;
      }
      if (precisionResolvableMaxOhm[i] <= 0.0f && vHi > 0.0f) precisionAuditCurve(i);
      float rMin = precisionResolvableMinOhm[i], rMax = precisionResolvableMaxOhm[i];
      if (vHi == 0.0f) {
        float a = 0, b = 0, c = 0, d = 0;
        if (fixtureLiveSpan(i, a, b, c, d)) { vLo = a; vHi = b; rMin = c; rMax = d; }
      }
      json += ",\"range_side\":";
      if (z == -3.0f && hasVpp && vHi > 0.0f && vpp > vHi)      json += "\"above\"";
      else if (z == -3.0f && hasVpp && vHi > 0.0f && vpp < vLo) json += "\"below\"";
      else                                                      json += "null";
      json += ",\"range_min_ohm\":" + String(rMin, 1);
      json += ",\"range_max_ohm\":" + String(rMax, 1);
    }
    // The live view needs the real uncertainty and the sequence number: the
    // first so a reading carries its error bar, the second so the sparkline
    // only advances on a genuinely NEW measurement rather than on every poll.
    json += ",\"sigma_pct\":";
    json += isfinite(precisionSigmaPct[i]) ? String(precisionSigmaPct[i], 3) : String("null");
    json += ",\"tissue_r_ohm\":";
    json += isfinite(tissueR[i]) ? String(tissueR[i], 1) : String("null");
    json += ",\"tissue_c_nf\":";
    json += isfinite(tissueCnF[i]) ? String(tissueCnF[i], 3) : String("null");
    json += ",\"diagnosis\":\"" + String(dxName(plantDx[i])) + "\"";
    json += ",\"status\":" + plainStatusJson(i, (hasZ ? z : -1.0f));
    json += ",\"novelty\":";
    json += noveltyJson(i);
    // Trend state. /live is the only surface the field portal reads, so it
    // has to carry these or the on-device panel has nothing to show.
    json += ",\"baseline_ohm\":";
    json += (baselineZ[i] > 0.0f) ? String(baselineZ[i], 1) : String("null");
    json += ",\"baseline_samples\":" + String(baselineCount[i]);
    json += ",\"stress_pct\":";
    json += stressJson(i);
    json += ",\"diurnal_amp_pct\":";
    json += (diurnalAmpPct[i] > 0.0f) ? String(diurnalAmpPct[i], 2) : String("null");
    json += plantTrendsJson(i);
    json += ",\"layer_outer_ohm\":";
    json += isfinite(layerOuterOhm[i]) ? String(layerOuterOhm[i], 1) : String("null");
    json += ",\"layer_middle_ohm\":";
    json += isfinite(layerMiddleOhm[i]) ? String(layerMiddleOhm[i], 1) : String("null");
    json += ",\"layer_inner_ohm\":";
    json += isfinite(layerInnerOhm[i]) ? String(layerInnerOhm[i], 1) : String("null");
    json += ",\"layer_ratio\":";
    json += isfinite(layerRatio[i]) ? String(layerRatio[i], 4) : String("null");
    json += ",\"layer_penetration_pct\":";
    json += isfinite(layerPenetrationPct[i]) ? String(layerPenetrationPct[i], 1) : String("null");
    json += ",\"layer_verdict\":\"" + jsonEscape(String(layerVerdict(i))) + "\"";
    json += ",\"temperature_c\":";
    json += isfinite(currentTemperatureC) ? String(currentTemperatureC, 2) : String("null");
    json += ",\"temperature_source\":\"" + temperatureSource + "\"";
    json += ",\"warm_up\":"; json += warmUpNow() ? "true" : "false";
    json += ",\"temperature_candidate_c\":";
    json += isfinite(currentNtcCandidateC) ? String(currentNtcCandidateC, 2) : String("null");
    json += ",\"temp_sensor_fitted\":" + String(cfgTempSensorFitted ? "true" : "false");
    json += ",\"z_comp25\":";
    json += (isfinite(precisionZComp25[i]) && precisionZComp25[i] > 0.0f)
              ? String(precisionZComp25[i], 1) : String("null");
    // Membrane capacitance and phase. These were hardcoded null, so even a
    // successful extraction could never reach the dashboard. They are real
    // now, and still null when genuinely unavailable -- the fixture has to
    // be characterised before an absolute |Z| exists to fit.
    json += ",\"cm\":";
    json += (isfinite(tissueCnF[i]) && tissueCnF[i] > 0.0f) ? String(tissueCnF[i], 3) : String("null");
    json += ",\"cm_phase\":";
    json += (isfinite(tissueCnFPhase[i]) && tissueCnFPhase[i] > 0.0f) ? String(tissueCnFPhase[i], 3) : String("null");
    json += ",\"cm_agree_pct\":";
    json += isfinite(tissueAgreePct[i]) ? String(tissueAgreePct[i], 1) : String("null");
    json += ",\"cm_fit_r2\":";
    json += isfinite(tissueFitR2[i]) ? String(tissueFitR2[i], 4) : String("null");
    json += ",\"tissue_r\":";
    json += (isfinite(tissueR[i]) && tissueR[i] > 0.0f) ? String(tissueR[i], 1) : String("null");
    json += ",\"phase\":";
    json += isfinite(tissuePhaseDeg[i]) ? String(tissuePhaseDeg[i], 2) : String("null");
    json += ",\"fixture_ready\":" + String(fixtureSolved[i] ? "true" : "false");
    json += ",\"sweep_age_ms\":" + String(tissueAtMs[i] ? (millis() - tissueAtMs[i]) : 0UL);
    json += ",\"z_low\":";
    json += (isfinite(dispersionLowZ[i]) && dispersionLowZ[i] > 0.0f) ? String(dispersionLowZ[i], 1) : String("null");
    json += ",\"z_high\":";
    json += (isfinite(dispersionHighZ[i]) && dispersionHighZ[i] > 0.0f) ? String(dispersionHighZ[i], 1) : String("null");
    json += ",\"z200\":null,\"z5k\":null,\"z50k\":null";
    json += ",\"quality_pct\":" + String(isfinite(snap[i].measurementQuality) ? snap[i].measurementQuality : 0.0f, 1);
    json += ",\"noise_mv\":" + String(isfinite(snap[i].measurementNoiseMv) ? snap[i].measurementNoiseMv : 0.0f, 3);
    json += ",\"robust_vpp_counts\":" + String((int)rawCounts[i]);
    json += ",\"low_mv\":" + String(lowMv[i], 3);
    json += ",\"high_mv\":" + String(highMv[i], 3);
    json += ",\"signal_mv\":" + String(signalMv[i], 3);
    json += ",\"sequence\":" + String(seq[i]);
    json += ",\"measure_duration_ms\":" + String(precisionLastDurationMs[i]);
    json += ",\"age_ms\":" + String(ageMs);
    json += ",\"calibrated\":" + String(precisionPartialCalibrationValid(i) ? "true" : "false");
    json += ",\"calibration_ready\":" + String(precisionCalibrationReady(i) ? "true" : "false");
    json += ",\"calibration_points\":" + String(precisionCalibrationCount[i]);
    json += ",\"gain_index\":" + String(precisionGainIndex[i]);
    json += ",\"calc\":" + String(snap[i].isCalculating ? "true" : "false");
    json += "}";
  }

  json += "]}";
  server.send(200, "application/json", json);
}

static bool plantGpioIsSafe(uint8_t gpio) {
#if PLANTAE_OCTAL_MEMORY_BUILD
  if (gpio == 15 || gpio == 16 || gpio == 17) return false;
#endif
  return true;
}

// Pick a duty resolution the LEDC peripheral can actually realise.
//
// The ESP32-S3 timer divider is a 10.8 fixed-point number:
//
//     div = f_clk / (f_out * 2^resolution),   1.0 <= div <= 1023.0
//
// The sketch asked for 100 Hz at 8-bit resolution, which needs
// div = 80 MHz / (100 * 256) = 3125 -- three times the hardware maximum. So
// ledcAttach() returned false on EVERY call and the excitation square wave was
// never generated. That single line is the reason the front end saw no
// response to drive, why a 10x change of probe resistance moved the output
// only a few percent, and why calibration could never converge. Raising the
// resolution shrinks the divider: at 14 bits, div = 48.8, comfortably in range.
static uint8_t ledcResolutionFor(uint32_t freq) {
  if (freq == 0) return 8;
  const double clk = 80000000.0;              // APB, the core's default source
  for (int res = 14; res >= 4; --res) {       // 14 is the S3 timer bit width
    const double div = clk / ((double)freq * (double)(1UL << res));
    if (div >= 1.0 && div <= 1023.0) return (uint8_t)res;
  }
  return 8;
}

// True if the last attach actually took. Surfaced by /diag so a dead drive can
// never again look like a wiring fault.
volatile bool driveAttachOk = false;
volatile uint8_t driveResolutionBits = 0;
// micros() at the instant the excitation started. The lock-in refers every
// sample phase to this, so phase is comparable across nodes and frequencies.
volatile uint32_t driveStartUs = 0;

// ---------------------------------------------------------------------------
// SINE EXCITATION (#5)
// ---------------------------------------------------------------------------
//
// The excitation is a square wave, and a square wave is not one frequency. At
// 50 % duty it carries the fundamental plus every odd harmonic: 3f at a third
// of the amplitude, 5f at a fifth, and so on. Tissue impedance is frequency
// dependent -- that dependence is the entire basis of the sweep -- so a "30 Hz"
// square is really probing 30, 90, 150, 210 Hz at once and reporting the sum.
// The lock-in rejects the harmonics from the ANSWER, but it cannot undo what
// the harmonics did on the way in: they push current through the membrane
// capacitance at frequencies where it looks quite different, and the phase
// measurement inherits the mess.
//
// The fix needs no DAC (the S3 does not have one). Run LEDC far above the
// measurement band and modulate its DUTY along a sine table; a passive RC
// low-pass then averages the carrier away and leaves the sine behind.
//
//   GPIO --[R]--+--[R]--+---> to the probe front end
//               |       |
//              [C]     [C]
//               |       |
//              GND     GND
//
// Two stages, because one leaves too much carrier. Cascaded passive stages
// load each other -- the true response is 1/(1 + 3sRC + (sRC)^2), not the
// square of one stage -- but well above the corner the roll-off is still
// 40 dB/decade, which is what matters here. Buffer between them with the spare
// LM358 half, or make the second R about 10x the first, if you want the corner
// where the arithmetic says it is.
//
// Two details that are easy to get wrong:
//
//   * The synthesised frequency must land on cfgDriveHz almost exactly. The
//     timer period is an integer number of microseconds, so an arbitrary
//     (points, period) pair can be hundreds of ppm off, and the lock-in
//     demodulates at the NOMINAL frequency -- any offset slips phase across
//     the integration window and quietly eats amplitude. sinePlan() searches
//     the table size for the pair with the smallest frequency error instead of
//     taking the first that fits. Measured across the sweep set it lands within
//     0..160 ppm (30 Hz: 123 points x 271 us, 10 ppm), against 1600..3500 ppm
//     for a fixed 128-point table. Worst amplitude loss over a 300 ms window
//     falls to 0.007 %.
//
//   * A sine does NOT deliver the same fundamental amplitude as the square it
//     replaces. A 0..Vdd square has a fundamental of 2*Vdd/pi = 0.637*Vdd peak;
//     this synthesiser, at 90 % modulation depth, gives 0.45*Vdd. Readings drop
//     by about 29 %, so every calibration point taken under the old waveform is
//     WRONG under the new one. Changing the waveform therefore re-audits the
//     calibration curve exactly the way changing the frequency does.
#define SINE_LUT_MAX          128
#define SINE_LUT_MIN           16
#define SINE_UPDATE_MIN_HZ   1500.0
#define SINE_UPDATE_MAX_HZ   6500.0
#define SINE_AMPLITUDE_FRAC   0.90f     // modulation depth; headroom at the rails
#define SINE_CARRIER_DEFAULT 150000UL
#define SINE_MIN_BITS           6      // 64 duty steps; below this the sine is
                                       // quantised more coarsely than the ADC
volatile uint8_t sineCarrierBits = 0;  // what actually attached, not what was asked

bool     cfgWaveSine  = false;                  // NVS "wsin" -- default: square
uint32_t cfgCarrierHz = SINE_CARRIER_DEFAULT;   // NVS "carhz"

static uint16_t sineLut[SINE_LUT_MAX];
volatile uint16_t sineLutN  = 0;
static volatile uint16_t sineIdx   = 0;
static volatile uint8_t  sineGpio  = 0xFF;
static esp_timer_handle_t sineTimer = nullptr;

volatile bool     sineActive     = false;   // true only while the timer runs
volatile bool     sineLastStartOk = false;  // latched: did the last start work?
volatile uint32_t sinePeriodUs   = 0;
volatile uint32_t sineUpdateHz   = 0;
volatile float    sineFreqErrPpm = NAN;
volatile bool     driveAttachedSine = false;
volatile uint8_t  sineFail = 0;   // 0 ok, 1 plan, 2 ledcAttach, 3 timer create,
                                  // 4 timer start, 5 never attempted
const char* sineFailName(uint8_t c) {
  switch (c) {
    case 0: return "ok";
    case 1: return "no workable table size for this frequency";
    case 2: return "ledcAttach refused the carrier";
    case 3: return "esp_timer_create failed";
    case 4: return "esp_timer_start_periodic failed";
    default: return "not attempted";
  }
}

// Runs in the esp_timer task (ESP_TIMER_TASK dispatch), not an ISR, so a plain
// ledcWrite() is legal here. Kept to one table read and one register write.
static void sineTimerCb(void*) {
  const uint8_t g = sineGpio;
  const uint16_t nPts = sineLutN;
  if (g == 0xFF || nPts == 0) return;
  uint16_t i = sineIdx;
  ledcWrite(g, sineLut[i]);
  if (++i >= nPts) i = 0;
  sineIdx = i;
}

// Choose the table size whose integer microsecond period reproduces driveHz
// most exactly, among sizes that keep the update rate in a sane band.
static bool sinePlan(uint32_t driveHz, uint16_t* outN, uint32_t* outPeriodUs,
                     float* outErrPpm) {
  if (driveHz == 0) return false;
  uint16_t bestN = 0; uint32_t bestP = 0; double bestErr = 1e30;
  for (uint16_t nPts = SINE_LUT_MIN; nPts <= SINE_LUT_MAX; ++nPts) {
    const double upd = (double)driveHz * (double)nPts;
    if (upd < SINE_UPDATE_MIN_HZ || upd > SINE_UPDATE_MAX_HZ) continue;
    const double exact = 1000000.0 / upd;
    const uint32_t per = (uint32_t)(exact + 0.5);
    if (per == 0) continue;
    const double fAct = 1000000.0 / ((double)per * (double)nPts);
    const double err  = fabs(fAct / (double)driveHz - 1.0);
    // Several table sizes can be exactly on frequency -- at 100 Hz every n that
    // divides 10000 is exact. Break the tie towards MORE points, which is a
    // smoother staircase and pushes the sampling images further from the
    // fundamental. Taking the first match would settle for 16 points where 50
    // are available at the same zero error.
    if (err < bestErr - 1e-12 ||
        (err < bestErr + 1e-12 && nPts > bestN)) {
      bestErr = err; bestN = nPts; bestP = per;
    }
  }
  if (bestN == 0) return false;
  *outN = bestN; *outPeriodUs = bestP; *outErrPpm = (float)(bestErr * 1e6);
  return true;
}

static void sineBuildLut(uint8_t resBits, uint16_t nPts) {
  const float full = (float)((1UL << resBits) - 1UL);
  const float mid  = full * 0.5f;
  const float amp  = mid * SINE_AMPLITUDE_FRAC;
  for (uint16_t i = 0; i < nPts; ++i) {
    const float ph = 6.28318530718f * (float)i / (float)nPts;
    float d = mid + amp * sinf(ph);
    if (d < 0.0f)  d = 0.0f;
    if (d > full)  d = full;
    sineLut[i] = (uint16_t)lroundf(d);
  }
  sineLutN = nPts;
}

static void sineStop() {
  if (sineTimer) {
    esp_timer_stop(sineTimer);
    esp_timer_delete(sineTimer);
    sineTimer = nullptr;
  }
  sineActive = false;
  sineGpio   = 0xFF;
  sineLutN   = 0;
  sineIdx    = 0;
}

static bool sineStart(uint8_t gpio, uint32_t driveHz) {
  sineStop();

  uint16_t nPts; uint32_t per; float ppm;
  sineLastStartOk = false;
  if (!sinePlan(driveHz, &nPts, &per, &ppm)) { sineFail = 1; return false; }

  uint8_t res = 0;
  ledcDetach(gpio);
  for (int8_t want = (int8_t)ledcResolutionFor(cfgCarrierHz);
       want >= SINE_MIN_BITS; --want) {
    if (ledcAttach(gpio, cfgCarrierHz, (uint8_t)want)) { res = (uint8_t)want; break; }
    ledcDetach(gpio);   // a failed attach can still have claimed the pin
  }
  if (res == 0) { sineFail = 2; return false; }
  sineCarrierBits = res;

  sineBuildLut(res, nPts);
  sineIdx  = 0;
  sineGpio = gpio;
  ledcWrite(gpio, sineLut[0]);

  esp_timer_create_args_t args = {};
  args.callback        = &sineTimerCb;
  args.arg             = nullptr;
  args.dispatch_method = ESP_TIMER_TASK;
  args.name            = "plantae_sine";
  if (esp_timer_create(&args, &sineTimer) != ESP_OK) {
    sineGpio = 0xFF; sineLutN = 0; sineFail = 3; return false;
  }
  if (esp_timer_start_periodic(sineTimer, (uint64_t)per) != ESP_OK) {
    esp_timer_delete(sineTimer); sineTimer = nullptr;
    sineGpio = 0xFF; sineLutN = 0; sineFail = 4; return false;
  }

  sineFail       = 0;
  sinePeriodUs   = per;
  sineUpdateHz   = (uint32_t)(1000000UL / per);
  sineFreqErrPpm = ppm;
  sineActive      = true;
  sineLastStartOk = true;
  driveResolutionBits = res;
  driveStartUs   = micros();     // phase reference: table index 0 starts here
  return true;
}



// Which channel/frequency the LEDC peripheral is currently driving, so a
// redundant re-attach can be skipped. 0xFF means "nothing attached".
// (Declared near the top; initialised here.)

// -------------------------------------------------------------
// Drive dropout watchdog
// -------------------------------------------------------------
// Measured failure, 11 Sep 2026. The excitation stopped and the device sat
// dead for hours: every reading rejected, nothing uploaded, and drive_ok
// still reporting true. It only recovered when a bench-console `sweep` was
// run by hand.
//
// The reason it could not self-heal is the early return below. It skips the
// attach when the CACHED state says this channel is already driving at this
// frequency -- so once the peripheral stops producing output while that
// cache still says "attached", nothing ever re-attaches it. The manual sweep
// worked only because it walks 30-200 Hz, and coming back to 30 Hz makes
// `freq == driveAttachedFreq` false.
//
// The periodic dispersion sweep would normally do the same every
// cfgSweepMinutes, which is why this is rare -- but it is skipped whenever
// hwAcquire() fails or a web handler has asked for the hardware, and a
// busy portal can starve it indefinitely.
//
// So: after a long run of rejected readings, force one fresh attach.
// Deliberately conservative. Re-attaching restarts the LEDC timer and
// disturbs the operating point the 10 uF coupling capacitor just spent
// 650 ms settling into, so thrashing it would be its own bug. 120 cycles is
// roughly two minutes, and the cooldown caps this at one extra settle per
// five minutes while the instrument is already producing nothing usable.
#define DRIVE_STUCK_CYCLES          120
#define DRIVE_REATTACH_COOLDOWN_MS  300000UL
#define DRIVE_MIN_OUTPUT_VPP_MV     20.0f

volatile bool driveForceReattach  = false;
uint32_t      driveRejectStreak   = 0;
uint32_t      driveReattachCount  = 0;
unsigned long driveLastReattachMs = 0;
float         driveLastVppMv      = NAN;   // what the ADC actually saw last cycle
bool          driveObservedVpp    = false; // has any witness reported at all?

// Called once per node per measurement cycle with whether the reading
// resolved. Nodes that cannot resolve even with a healthy drive are ignored
// entirely -- see driveClassifyObservation() for why, and for the phantom
// channel that made this necessary.
static void driveObserveCycle(uint8_t plantIdx, bool resolved, float vppMv) {
  const DriveObservation obs =
      driveClassifyObservation(precisionCalibrationReady(plantIdx), resolved);
  if (obs == DRIVE_OBS_IGNORE) return;

  // Only a witness may set the published drive health. Letting every node
  // write it meant the LAST node in the loop decided what the drive looked
  // like, so an unwired channel reporting 0.15 mV made /diag print
  // drive_output_ok:false on the same line as driven_vpp_mv:241.05.
  driveLastVppMv    = vppMv;
  driveObservedVpp  = true;
  if (obs == DRIVE_OBS_CLEAR) { driveRejectStreak = 0; return; }
  ++driveRejectStreak;
  if (!driveShouldReattach(driveRejectStreak, DRIVE_STUCK_CYCLES,
                           driveLastReattachMs != 0,
                           (uint32_t)(millis() - driveLastReattachMs),
                           DRIVE_REATTACH_COOLDOWN_MS)) return;
  driveForceReattach  = true;
  driveLastReattachMs = millis();
  driveReattachCount++;
  driveRejectStreak   = 0;
}

void enablePlantDriveFreq(uint8_t plantIdx, uint32_t freq) {
  // Already driving exactly this channel at this frequency: do nothing.
  //
  // Two reasons this matters. First, ledcAttach() returns FALSE when the pin is
  // already attached, and it does so silently -- no IDF error is logged. A
  // single /diag call attaches three times (inside measureOffsetBaseline, then
  // directly, then again at the top of measurePrecisionVpp), so the last one
  // failed and cleared driveAttachOk even though the drive was running
  // perfectly. The signal check then reported "excitation generator did not
  // start" next to 576 mV of measured response, and the capture handler refused
  // to calibrate a front end that was working.
  //
  // Second, re-attaching restarts the LEDC timer and disturbs the operating
  // point the 10 uF coupling capacitor just spent 650 ms settling into, so the
  // redundant calls were adding avoidable noise to every reading.
  // The waveform is part of the identity of "already driving this": switching
  // square<->sine changes the amplitude by ~29 %, so a stale match here would
  // silently keep the old waveform running.
  // driveForceReattach is the watchdog's override: the cached state can be
  // stale in exactly the way that leaves the probe dead, so one forced pass
  // through the attach below is the only way back.
  if (!driveForceReattach &&
      plantIdx == driveAttachedIdx && freq == driveAttachedFreq &&
      driveAttachOk && driveAttachedSine == cfgWaveSine) {
    return;
  }
  driveForceReattach = false;

  // Iterate over MAX_PLANTS, not numActivePlants: if the active-node count is
  // ever reduced at runtime, a channel that was previously driven would
  // otherwise be left attached and oscillating into a plant nobody is reading.
  for (uint8_t i = 0; i < MAX_PLANTS; i++) {
    // The safety check now guards the detach path too. Previously it only
    // guarded the attach branch, so an unsafe pin still got ledcDetach() and
    // pinMode() applied to it on every single measurement cycle.
    if (!plantGpioIsSafe(plants[i].gpio)) continue;

    if (i == plantIdx) {
      sineStop();                       // whatever ran before, stop it cleanly
      if (cfgWaveSine) {
        driveAttachOk = sineStart(plants[i].gpio, freq);
        if (driveAttachOk) {
          driveAttachedIdx  = plantIdx;
          driveAttachedFreq = freq;
          driveAttachedSine = true;
        } else {
          // Fall back to the square wave rather than leaving the probe dead.
          // A degraded excitation still measures; no excitation measures
          // nothing, and that failure has already cost this project weeks.
          const uint8_t res = ledcResolutionFor(freq);
          ledcDetach(plants[i].gpio);
          driveAttachOk = ledcAttach(plants[i].gpio, freq, res);
          if (driveAttachOk) {
            driveResolutionBits = res;
            driveAttachedIdx    = plantIdx;
            driveAttachedFreq   = freq;
            driveAttachedSine   = false;
            ledcWrite(plants[i].gpio, (uint32_t)1 << (res - 1));
            driveStartUs        = micros();
          }
        }
        if (!driveAttachOk) {
          driveResolutionBits = 0; driveAttachedIdx = 0xFF; driveAttachedFreq = 0;
        }
      } else {
        const uint8_t res = ledcResolutionFor(freq);
        // Detach first so the attach below is always a fresh one and its return
        // value means what it says.
        ledcDetach(plants[i].gpio);
        driveAttachOk = ledcAttach(plants[i].gpio, freq, res);
        if (driveAttachOk) {
          driveResolutionBits = res;
          driveAttachedIdx    = plantIdx;
          driveAttachedFreq   = freq;
          driveAttachedSine   = false;
          ledcWrite(plants[i].gpio, (uint32_t)1 << (res - 1));   // 50 % duty
          driveStartUs        = micros();
        } else {
          driveResolutionBits = 0;
          driveAttachedIdx    = 0xFF;
          driveAttachedFreq   = 0;
        }
      }
    } else {
      ledcDetach(plants[i].gpio);
      pinMode(plants[i].gpio, INPUT);
    }
  }
}

void disableAllDrives() {
  sineStop();
  for (uint8_t i = 0; i < MAX_PLANTS; i++) {
    if (!plantGpioIsSafe(plants[i].gpio)) continue;
    ledcDetach(plants[i].gpio);
    pinMode(plants[i].gpio, INPUT);
  }
  // Nothing is attached any more. Do NOT clear driveAttachOk: it records
  // whether the generator can start, which is what the diagnostics report, and
  // every measurement path ends with a disable.
  driveAttachedIdx  = 0xFF;
  driveAttachedFreq = 0;
  driveAttachedSine = false;
}

static adsGain_t precisionGainFromIndex(uint8_t idx) {
  switch (idx) {
    case 0: return GAIN_TWOTHIRDS;
    case 1: return GAIN_ONE;
    case 2: return GAIN_TWO;
    case 3: return GAIN_FOUR;
    case 4: return GAIN_EIGHT;
    default: return GAIN_SIXTEEN;
  }
}

static float precisionMvPerCount(uint8_t idx) {
  // ADS1115 FSR / 65536, from the TI datasheet.
  switch (idx) {
    case 0: return 0.1875f;
    case 1: return 0.1250f;
    case 2: return 0.0625f;
    case 3: return 0.03125f;
    case 4: return 0.015625f;
    default: return 0.0078125f;
  }
}

static float precisionGainMaxMv(uint8_t idx) {
  switch (idx) {
    case 0: return 6144.0f;
    case 1: return 4096.0f;
    case 2: return 2048.0f;
    case 3: return 1024.0f;
    case 4: return 512.0f;
    default: return 256.0f;
  }
}


void precisionUpdateCalibrationCount(uint8_t plantIdx) {
  if (plantIdx >= MAX_PLANTS) return;

  uint8_t count = 0;
  for (uint8_t i = 0; i < PRECISION_POINTS; i++) {
    if (precisionVppMv[plantIdx][i] >= PRECISION_MIN_VPP_MV) count++;
  }
  precisionCalibrationCount[plantIdx] = count;
}

void precisionResetRHistory(uint8_t plantIdx) {
  if (plantIdx >= MAX_PLANTS) return;
  precisionRHistoryCount[plantIdx] = 0;
  for (uint8_t i = 0; i < 3; i++) {
    precisionRHistory[plantIdx][i] = 0.0f;
  }
}

void loadPrecisionCalibration() {
  if (nvsLock()) {
    prefs.begin("prcal", true);
  
    uint32_t version = prefs.getUInt("version", 0);
  
    for (uint8_t n = 0; n < MAX_PLANTS; n++) {
      for (uint8_t i = 0; i < PRECISION_POINTS; i++) {
        char key[12];
        snprintf(key, sizeof(key), "n%u_%u", n, i);
  
        precisionVppMv[n][i] =
          (version == precisionCalibrationVersion)
            ? prefs.getFloat(key, 0.0f)
            : 0.0f;
      }
  
      char gainKey[8];
      snprintf(gainKey, sizeof(gainKey), "g%u", n);
      precisionGainIndex[n] = prefs.getUChar(gainKey, 2);
    }
  
    prefs.end();
    nvsUnlock();
  }

  for (uint8_t n = 0; n < MAX_PLANTS; n++) {
    precisionGainIndex[n] = min<uint8_t>(precisionGainIndex[n], 5);
    precisionUpdateCalibrationCount(n);
    precisionResetRHistory(n);
    // Re-derive the transfer-function fit from the restored curve.
    precisionFitModel(n);
  }
}

void savePrecisionCalibrationPoint(uint8_t plantIdx, uint8_t pointIdx, float vppMv) {
  if (plantIdx >= MAX_PLANTS || pointIdx >= PRECISION_POINTS || !isfinite(vppMv))
    return;

  if (nvsLock()) {
    prefs.begin("prcal", false);
    prefs.putUInt("version", precisionCalibrationVersion);
  
    char key[12];
    snprintf(key, sizeof(key), "n%u_%u", plantIdx, pointIdx);
    prefs.putFloat(key, vppMv);
  
    char gainKey[8];
    snprintf(gainKey, sizeof(gainKey), "g%u", plantIdx);
    prefs.putUChar(gainKey, precisionGainIndex[plantIdx]);
  
    prefs.end();
    nvsUnlock();
  }

  precisionVppMv[plantIdx][pointIdx] = vppMv;
  precisionUpdateCalibrationCount(plantIdx);
  precisionResetRHistory(plantIdx);
  // Every new reference point changes the fit, so re-solve immediately.
  precisionFitModel(plantIdx);
}

static float precisionAnchorTolerance(float anchorVppMv) {
  if (!isfinite(anchorVppMv) || anchorVppMv <= 0.0f) return PRECISION_ANCHOR_TOLERANCE_MV;
  return max(PRECISION_ANCHOR_TOLERANCE_MV,
             fabsf(anchorVppMv) * (PRECISION_ANCHOR_TOLERANCE_PCT / 100.0f));
}

static int precisionFindBestAnchor(uint8_t plantIdx, float vppMv, float* errorPctOut) {
  // An anchor the audit rejected must never be snapped to.
  if (errorPctOut) *errorPctOut = NAN;
  if (plantIdx >= MAX_PLANTS || !isfinite(vppMv) || vppMv <= 0.0f) return -1;

  int best = -1;
  int second = -1;
  float bestScore = INFINITY;
  float secondScore = INFINITY;

  for (uint8_t i = 0; i < PRECISION_POINTS; ++i) {
    const float anchor = precisionVppMv[plantIdx][i];
    if (!precisionPointUsable[plantIdx][i]) continue;
    if (!(anchor >= PRECISION_MIN_VPP_MV)) continue;

    const float tolerance = precisionAnchorTolerance(anchor);
    const float error = fabsf(vppMv - anchor);
    if (error > tolerance) continue;

    const float score = error / tolerance;
    if (score < bestScore) {
      secondScore = bestScore;
      second = best;
      bestScore = score;
      best = i;
    } else if (score < secondScore) {
      secondScore = score;
      second = i;
    }
  }

  if (best < 0) return -1;

  // If two anchors overlap, the VPP->R mapping is physically ambiguous.
  // Refuse to invent a resistance in that case.
  if (second >= 0 && (secondScore - bestScore) < 0.12f) return -2;

  if (errorPctOut) {
    *errorPctOut = (precisionOhms[best] > 0.0f)
      ? (fabsf(vppMv - precisionVppMv[plantIdx][best]) /
         max(precisionVppMv[plantIdx][best], 0.001f)) * 100.0f
      : NAN;
  }
  return best;
}

// =====================================================================
// CURVE AUDIT
//
// A calibration curve is only invertible if voltage rises with resistance.
// When it does not, the resolver has no way to choose between the anchors
// that share a voltage, and it will snap to whichever is nearest -- which
// is how a 10 kOhm probe was reported as 330 Ohm.
//
// Capture-time validation stops NEW bad points being stored, but a curve
// captured before that check existed is still on the device. So the stored
// set is audited every time it is loaded or changed, and the largest
// self-consistent subset is what the resolver is allowed to use. The
// excluded points are kept and reported rather than deleted, because they
// are evidence about where the front end runs out of resolution.
//
// "Largest consistent subset" is the longest strictly-increasing
// subsequence of Vpp when the points are ordered by resistance. n is at
// most 24, so the textbook O(n^2) dynamic program is instant.
// =====================================================================

bool  precisionPointUsable[MAX_PLANTS][PRECISION_POINTS] = {};
uint8_t precisionUsableCount[MAX_PLANTS] = {};
float precisionResolvableMinOhm[MAX_PLANTS] = {};
float precisionResolvableMaxOhm[MAX_PLANTS] = {};

void precisionAuditCurve(uint8_t node) {
  if (node >= MAX_PLANTS) return;
  for (uint8_t i = 0; i < PRECISION_POINTS; ++i) precisionPointUsable[node][i] = false;
  precisionUsableCount[node] = 0;
  precisionResolvableMinOhm[node] = 0.0f;
  precisionResolvableMaxOhm[node] = 0.0f;

  // Gather captured points. precisionOhms is already ascending, so index
  // order IS resistance order.
  int idx[PRECISION_POINTS];
  int n = 0;
  for (uint8_t i = 0; i < PRECISION_POINTS; ++i)
    if (precisionVppMv[node][i] >= PRECISION_MIN_VPP_MV) idx[n++] = i;
  if (n == 0) return;
  if (n == 1) {
    precisionPointUsable[node][idx[0]] = true;
    precisionUsableCount[node] = 1;
    precisionResolvableMinOhm[node] = precisionResolvableMaxOhm[node] = precisionOhms[idx[0]];
    return;
  }

  // Two anchors closer together than this in voltage are not distinguishable
  // by a measurement whose own noise is a few tenths of a millivolt, so an
  // increase smaller than the margin does not count as an increase.
  const float margin = max(4.0f * max(precisionNoiseMv[node], 0.05f), 0.5f);

  int best[PRECISION_POINTS];
  int prev[PRECISION_POINTS];
  int bestEnd = 0;
  for (int i = 0; i < n; ++i) {
    best[i] = 1;
    prev[i] = -1;
    for (int j = 0; j < i; ++j) {
      if (precisionVppMv[node][idx[i]] > precisionVppMv[node][idx[j]] + margin &&
          best[j] + 1 > best[i]) {
        best[i] = best[j] + 1;
        prev[i] = j;
      }
    }
    if (best[i] > best[bestEnd]) bestEnd = i;
  }

  int count = 0;
  for (int k = bestEnd; k >= 0; k = prev[k]) {
    precisionPointUsable[node][idx[k]] = true;
    ++count;
    if (prev[k] < 0) break;
  }
  precisionUsableCount[node] = (uint8_t)count;

  float lo = 0.0f, hi = 0.0f;
  for (uint8_t i = 0; i < PRECISION_POINTS; ++i) {
    if (!precisionPointUsable[node][i]) continue;
    if (lo == 0.0f) lo = precisionOhms[i];
    hi = precisionOhms[i];
  }
  precisionResolvableMinOhm[node] = lo;
  precisionResolvableMaxOhm[node] = hi;
}

static bool precisionBuildInverseOrder(uint8_t plantIdx, int* order, int& count) {
  count = 0;
  if (plantIdx >= MAX_PLANTS || !order) return false;

  for (uint8_t i = 0; i < PRECISION_POINTS; ++i) {
    // Anchors the audit rejected are exactly the ones that make this map
    // ambiguous, so they are never admitted to it.
    if (!precisionPointUsable[plantIdx][i]) continue;
    if (precisionVppMv[plantIdx][i] >= PRECISION_MIN_VPP_MV)
      order[count++] = i;
  }

  // Sort by measured VPP, because the real analog transfer function does not
  // have to be monotonic when viewed in resistor-value order.
  for (int i = 1; i < count; ++i) {
    int key = order[i];
    float keyV = precisionVppMv[plantIdx][key];
    int j = i - 1;
    while (j >= 0 && precisionVppMv[plantIdx][order[j]] > keyV) {
      order[j + 1] = order[j];
      --j;
    }
    order[j + 1] = key;
  }

  // A duplicate/near-duplicate VPP makes the inverse function ambiguous.
  for (int i = 1; i < count; ++i) {
    if (fabsf(precisionVppMv[plantIdx][order[i]] -
              precisionVppMv[plantIdx][order[i - 1]]) < PRECISION_MIN_ANCHOR_GAP_MV) {
      return false;
    }
  }

  return count > 0;
}

bool precisionCalibrationReady(uint8_t plantIdx) {
  if (plantIdx >= MAX_PLANTS) return false;
  precisionUpdateCalibrationCount(plantIdx);
  if (precisionCalibrationCount[plantIdx] < PRECISION_MIN_CAL_POINTS) return false;

  int order[PRECISION_POINTS];
  int count = 0;
  return precisionBuildInverseOrder(plantIdx, order, count) &&
         count >= PRECISION_MIN_CAL_POINTS;
}

bool precisionPartialCalibrationValid(uint8_t plantIdx) {
  if (plantIdx >= MAX_PLANTS) return false;
  precisionUpdateCalibrationCount(plantIdx);
  return precisionCalibrationCount[plantIdx] >= PRECISION_MIN_CAL_POINTS;
}

static void sortFloatArray(float* a, int n) {
  for (int i = 1; i < n; i++) {
    float x = a[i];
    int j = i - 1;
    while (j >= 0 && a[j] > x) {
      a[j + 1] = a[j];
      j--;
    }
    a[j + 1] = x;
  }
}

static float medianFloat(const float* a, int n) {
  if (n <= 0) return 0.0f;
  if (n & 1) return a[n / 2];
  return 0.5f * (a[n / 2 - 1] + a[n / 2]);
}

static float precisionHistoryMedian(uint8_t plantIdx, float value) {
  if (plantIdx >= MAX_PLANTS || !isfinite(value) || value <= 0.0f)
    return value;

  uint8_t n = precisionRHistoryCount[plantIdx];

  if (n < 3) {
    precisionRHistory[plantIdx][n] = value;
    precisionRHistoryCount[plantIdx] = n + 1;
  } else {
    precisionRHistory[plantIdx][0] = precisionRHistory[plantIdx][1];
    precisionRHistory[plantIdx][1] = precisionRHistory[plantIdx][2];
    precisionRHistory[plantIdx][2] = value;
  }

  float tmp[3];
  n = precisionRHistoryCount[plantIdx];
  for (uint8_t i = 0; i < n; i++) tmp[i] = precisionRHistory[plantIdx][i];
  sortFloatArray(tmp, n);
  return medianFloat(tmp, n);
}

// Does the gain search actually need to run this cycle?
//
// The search costs ~87 ms at 30 Hz (56 conversions to span 2.5 cycles) out of
// a ~500 ms measurement, and on a stable channel it re-derives the same answer
// every single time -- measured on a fixed 10 k reference, the gain index sat
// at 4 for 22 consecutive readings. Skipping it when the range is already
// comfortable is most of the reason the live readout updates in visible steps
// rather than continuously.
//
// The guard is deliberately conservative: anything approaching either end of
// the range pays for the search, because a clipped waveform fits to a
// plausible, stable and completely wrong amplitude.
static bool precisionGainNeedsProbe(uint8_t plantIdx) {
  if (plantIdx >= MAX_PLANTS) return true;
  if (precisionCalibrationInProgress) return true;   // never economise on a curve point
  if (precisionGainIndex[plantIdx] > 5) return true; // no range chosen yet
  if (precisionLastSaturated[plantIdx]) return true; // it clipped last time

  const int16_t c = precisionLastRawVppCounts[plantIdx];
  if (c <= 0) return true;
  // Comfortable band, 8 %..75 % of full scale. Outside it the neighbouring
  // range may genuinely be the better one, so pay for the search.
  if (c > 24576 || c < 2600) return true;

  // Cheap insurance against drifting out of band without ever tripping the
  // limits above.
  if ((precisionMeasurementSequence[plantIdx] % 16) == 0) return true;
  return false;
}

static int precisionSelectGain(uint8_t plantIdx, uint32_t freqHz) {
  if (!adsConnected || plantIdx >= MAX_PLANTS) return -1;

  // How many conversions span at least 2.5 full cycles of the excitation?
  //
  // This used to be a flat 16. At 100 Hz that was about two whole cycles and
  // the peak-to-peak span it measured was real. When the primary frequency
  // moved to 30 Hz the period became 33.3 ms while 16 single-shot reads still
  // took only ~20 ms -- SIX TENTHS of a cycle. The search could sit entirely
  // on one half of the square wave, see almost no span, and promote the gain
  // to a range that then clipped during the real acquisition. A clipped
  // waveform fits to a nearly constant amplitude, which is why every
  // reference below 10 k read back as roughly the same 75-82 mV and the
  // calibration curve lost its monotonicity down there.
  const uint32_t f = freqHz ? freqHz : PRECISION_TEST_FREQ_HZ;
  const float convMs = 1.5f;                       // single-shot + I2C overhead
  uint16_t nProbe = (uint16_t)ceilf(2.5f * (1000.0f / (float)f) / convMs);
  nProbe = (uint16_t)constrain((int)nProbe, 16, 96);

  uint8_t gainIdx = min<uint8_t>(precisionGainIndex[plantIdx], 5);
  precisionLastSaturated[plantIdx] = false;
  bool converged = false;
  uint8_t lastRailHits = 0;

  for (uint8_t pass = 0; pass < 6; pass++) {
    ads.setGain(precisionGainFromIndex(gainIdx));
    // Two throwaway conversions, not one: the first completes with the PGA
    // still settling from the previous range.
    (void)ads.readADC_Differential_0_1();
    (void)ads.readADC_Differential_0_1();

    int16_t minRaw = 32767;
    int16_t maxRaw = -32768;
    uint8_t railHits = 0;

    for (uint16_t i = 0; i < nProbe; i++) {
      const int16_t raw = ads.readADC_Differential_0_1();
      minRaw = min(minRaw, raw);
      maxRaw = max(maxRaw, raw);
      // A conversion pinned at full scale means the signal is clipping. The
      // peak-to-peak span alone cannot reveal this: a hard-clipped waveform
      // reports a PLAUSIBLE, STABLE, and completely wrong amplitude, which is
      // exactly the failure the anti-synthetic policy exists to prevent.
      if (raw >= 32760 || raw <= -32760) railHits++;
    }

    const int rawVpp = (int)maxRaw - (int)minRaw;
    lastRailHits = railHits;

    if (railHits > 0 && gainIdx > 0) {
      gainIdx--;
      continue;
    }
    if (rawVpp > PRECISION_MAX_RAW_VPP && gainIdx > 0) {
      gainIdx--;
      continue;
    }
    // Step up while the signal is using less than half the target window.
    //
    // The previous rule also required rawVpp < 2500, which is far below what
    // the doubling actually permits: a signal sitting at 3000 counts stayed
    // pinned at a low gain and threw away roughly two bits of resolution on
    // every reading. Stepping up below half the 12000-count target lands the
    // result near the target itself, and the step-down threshold (28500) is
    // more than 2x higher, so the two rules cannot chase each other.
    if (gainIdx < 5 &&
        rawVpp < (PRECISION_TARGET_RAW_VPP / 2) &&
        (rawVpp * 2) < PRECISION_MAX_RAW_VPP) {
      gainIdx++;
      continue;
    }

    // Converged. Record whether we are still clipping at the lowest gain,
    // which means the front end itself is overdriven and no gain choice can
    // rescue the reading.
    precisionLastSaturated[plantIdx] = (railHits > 0);
    converged = true;
    break;
  }

  // Exhausting all six passes without converging leaves the saturation flag at
  // its initial false, which reports a clipped reading as clean. Only a `break`
  // means the range was actually validated.
  if (!converged) precisionLastSaturated[plantIdx] = lastRailHits > 0;

  precisionGainIndex[plantIdx] = gainIdx;
  return gainIdx;
}

// Sample the amplifier output with excitation OFF.
//
// Whatever appears here is not signal: it is AD620 input offset, LM358 offset,
// mid-rail error and ambient pickup. Recording it every cycle turns a silent
// drift into a visible, trendable number, and a large value is a direct
// indication that the analog front end has a fault.
//
// Caller must already hold hwMutex.
// =====================================================================
// TEMPERATURE
//
// This is the single largest accuracy lever left on this instrument, and
// it is worth being precise about why.
//
// Conduction through sap is electrolytic, and electrolytic conductivity
// rises roughly 2 % per degree C. The measurement's own repeatability is
// now 0.5 %. So a ONE DEGREE change in the greenhouse moves the reading
// four times further than the instrument's noise floor -- and the
// `acc` experiments showed exactly that signature: the mean walked about
// 1.2 % in one direction across each two-minute pass while the per-run
// scatter stayed small. Drift, not noise, is the dominant error, and
// temperature is the leading suspect.
//
// Until this existed the firmware reported temperature_source = "none"
// and impedance_z_comp25 equal to the raw value, which was honest but
// useless: a plant getting thirsty and the sun coming out looked
// identical.
//
// WHY AN NTC ON A3 RATHER THAN A DS18B20
// A DS18B20 needs OneWire + DallasTemperature, neither of which is
// installed here, and adding libraries makes the build harder to
// reproduce. The ADS1115's fourth input is free, it is 16-bit, and a
// 10 k NTC in a divider resolves far better than 0.01 C on that scale.
// No new dependency, one resistor and one thermistor.
//
//   3V3 ---[ R_series 10k 1% ]---+--- A3
//                                |
//                             [ NTC 10k ]
//                                |
//                               GND
//
// The Beta equation is used rather than full Steinhart-Hart because a
// single Beta is accurate to a few tenths of a degree over 0-50 C, which
// is far better than the 2 %/C effect being corrected, and it needs one
// calibration constant instead of three.
// =====================================================================

#define TEMP_ADC_CHAN            3        // ADS1115 A3
#define TEMP_ADC_GAIN            GAIN_ONE // +/-4.096 V covers a 3V3 divider
#define TEMP_SAMPLES             8

// Thermistor parameters. Settable at runtime because "10k NTC" covers a
// wide range of Beta values and the series resistor may not be exactly 10k.
float cfgNtcR0     = 10000.0f;   // resistance at T0
float cfgNtcBeta   = 3950.0f;    // Beta, typically printed on the part
float cfgNtcSeries = 10000.0f;   // the fixed resistor in the divider
float cfgNtcT0C    = 25.0f;      // reference temperature for R0

// Is a thermistor actually FITTED?
//
// Every existing guard in readTemperatureNTC() tests whether the number is
// *possible*, not whether it is *real*, and a stable wrong number passes all of
// them. On 2026-09-10 the A3 divider sat at 2116 ohm, which the beta equation
// turns into 64.5 degC -- inside the -30..+90 accept band, inside the
// 200 ohm..400 k resistance band, not rail-to-rail, and steady to 0.1 degC
// across 60 consecutive measurements. Nothing in the code could tell it from a
// room at 64 degrees.
//
// It was not harmless. temperatureCompensate() multiplies by
// 1 + 0.02 * (64.5 - 25) = 1.79, so every z_comp25 published was inflated by
// 79 % -- 40.1 k read as 71.7 k -- and the 0.2..5.0 plausibility clamp waved it
// through. Worse, the diurnal thermal-share work consumes exactly that value,
// so it would have "corrected" the daily rhythm using a temperature nobody had
// confirmed exists.
//
// So compensation now requires a human to say the sensor is there. The reading
// is still taken and still published as `temperature_candidate_c`, because you
// need to see the number to decide whether to trust it -- but until the flag is
// set, currentTemperatureC stays NAN and z_comp25 is null. Not compensating is
// a known quantity; compensating by an unknown factor is not.
bool  cfgTempSensorFitted = false;
float currentNtcCandidateC = NAN;   // what the divider says, confirmed or not

float currentNtcOhm   = NAN;     // last computed thermistor resistance

// ---------------------------------------------------------------------
// SHT41 air temperature and relative humidity, on the shared I2C bus at
// 0x44. This is the AIR around the plant. It is reported next to the
// reading and is never used to correct it: the leaf thermistor does that.
// Every frame is CRC-checked, so a missing or half-connected sensor gives
// "not present", not a number.
// ---------------------------------------------------------------------
#define SHT41_ADDR        0x44
#define SHT41_PERIOD_MS   5000UL
float    airTempC      = NAN;
float    airRhPct      = NAN;
bool     sht41Present  = false;
uint32_t sht41LastMs   = 0;
uint8_t  sht41Misses   = 0;

static uint8_t sht4xCrc(const uint8_t* d) {
  uint8_t c = 0xFF;
  for (uint8_t i = 0; i < 2; ++i) {
    c ^= d[i];
    for (uint8_t b = 0; b < 8; ++b) c = (c & 0x80) ? (uint8_t)((c << 1) ^ 0x31) : (uint8_t)(c << 1);
  }
  return c;
}

// Caller must hold i2cMutex.
static void readSht41() {
  if (sht41LastMs != 0 && (millis() - sht41LastMs) < SHT41_PERIOD_MS) return;
  sht41LastMs = millis();
  bool ok = false;
  Wire.beginTransmission(SHT41_ADDR);
  Wire.write(0xFD);                               // high-repeatability T + RH
  if (Wire.endTransmission() == 0) {
    delay(10);                                    // conversion takes up to 8.3 ms
    uint8_t b[6];
    if (Wire.requestFrom((int)SHT41_ADDR, 6) == 6) {
      for (uint8_t i = 0; i < 6; ++i) b[i] = Wire.read();
      if (sht4xCrc(b) == b[2] && sht4xCrc(b + 3) == b[5]) {
        const uint16_t rt = ((uint16_t)b[0] << 8) | b[1];
        const uint16_t rh = ((uint16_t)b[3] << 8) | b[4];
        const float t = -45.0f + 175.0f * (float)rt / 65535.0f;
        float h = -6.0f + 125.0f * (float)rh / 65535.0f;
        if (h < 0.0f) h = 0.0f;
        if (h > 100.0f) h = 100.0f;
        airTempC = t; airRhPct = h; ok = true;
      }
    }
  }
  if (ok) { sht41Present = true; sht41Misses = 0; }
  else if (++sht41Misses >= 3) { sht41Present = false; airTempC = NAN; airRhPct = NAN; sht41Misses = 3; }
}
int16_t currentNtcRaw = 0;

// Caller must hold i2cMutex and hwMutex.
static bool readTemperatureNTC(float& outC) {
  if (!adsConnected) return false;

  ads.setGain(TEMP_ADC_GAIN);
  (void)ads.readADC_SingleEnded(TEMP_ADC_CHAN);   // discard the first after a range change

  int32_t sum = 0;
  int16_t mn = 32767, mx = -32768;
  for (uint8_t i = 0; i < TEMP_SAMPLES; ++i) {
    const int16_t v = ads.readADC_SingleEnded(TEMP_ADC_CHAN);
    sum += v; mn = min(mn, v); mx = max(mx, v);
  }
  // Drop the extremes, so one noisy conversion cannot move the answer.
  const float counts = (float)(sum - mn - mx) / (float)(TEMP_SAMPLES - 2);
  currentNtcRaw = (int16_t)lroundf(counts);

  const float lsbV = 4.096f / 32768.0f;          // GAIN_ONE
  const float v = counts * lsbV;
  const float vcc = 3.3f;

  // Divider is 3V3 - Rseries - node - NTC - GND, so the node voltage rises
  // with thermistor resistance and therefore FALLS as it gets hotter.
  if (!(v > 0.02f) || v > (vcc - 0.02f)) {        // rail-to-rail: nothing fitted
    currentNtcOhm = NAN;
    return false;
  }
  const float rNtc = cfgNtcSeries * v / (vcc - v);
  currentNtcOhm = rNtc;

  // Outside this band the part is open, shorted, or not a 10 k NTC at all.
  if (!(rNtc > 200.0f && rNtc < 400000.0f)) return false;

  const float t0K = cfgNtcT0C + 273.15f;
  const float invT = 1.0f / t0K + (1.0f / cfgNtcBeta) * logf(rNtc / cfgNtcR0);
  if (!(invT > 0.0f)) return false;
  const float tC = 1.0f / invT - 273.15f;

  // A plant sensor reading -40 C or +120 C is a wiring fault, not weather.
  if (!(tC > -30.0f && tC < 90.0f)) return false;

  outC = tC;
  return true;
}

static float measureOffsetBaseline(uint8_t plantIdx) {
  if (!adsConnected || plantIdx >= MAX_PLANTS) return NAN;

  disableAllDrives();
  vTaskDelay(pdMS_TO_TICKS(12));

  if (i2cMutex && xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(120)) != pdTRUE) return NAN;

  const uint8_t gainIdx = min<uint8_t>(precisionGainIndex[plantIdx], 5);
  ads.setGain(precisionGainFromIndex(gainIdx));
  (void)ads.readADC_Differential_0_1();
  (void)ads.readADC_Differential_0_1();

  const int N = 16;
  float acc = 0.0f;
  for (int i = 0; i < N; ++i) acc += (float)ads.readADC_Differential_0_1();

  if (i2cMutex) xSemaphoreGive(i2cMutex);

  // Re-energise the channel we are about to measure.
  enablePlantDriveFreq(plantIdx, cfgDriveHz);
  vTaskDelay(pdMS_TO_TICKS(20));

  return (acc / (float)N) * precisionMvPerCount(gainIdx);
}

// =====================================================================
// COHERENT (LOCK-IN) DETECTION
//
// This replaces the sorted-median peak-to-peak estimator, which was the
// direct cause of readings that jumped several percent between identical
// runs on the same resistor.
//
// Why the old estimator drifted
// -----------------------------
// It sorted 64 samples, split them in half, and took the median of each
// half as the "low" and "high" rail. Three things go wrong with that:
//
//   1. NO MAINS REJECTION. PRECISION_MAINS_WINDOW_MS was defined with a
//      comment about integrating whole 50/60 Hz cycles "the same trick a
//      bench DMM uses when it quotes NPLC" -- and then never used. The
//      acquisition ran for ~223 ms, which is 11.15 cycles of 50 Hz. The
//      leftover 0.15 of a cycle does not cancel, so whatever mains hum is
//      on the probe leads lands straight in the answer with a phase that
//      differs on every run. That alone explains a few percent of swing.
//
//   2. NOISE INFLATES IT. The split-median is biased outward: additive
//      noise pushes the upper population's median up and the lower one's
//      down, so Vpp reads high, and the bias GROWS with noise. It is not a
//      constant offset that calibration can absorb.
//
//   3. EDGE SAMPLES ARE ARBITRARY. Samples caught during a square-wave
//      transition sort into whichever half they happen to land in.
//
// What replaces it
// ----------------
// A software lock-in amplifier. We generate the excitation ourselves, so
// its frequency is known exactly. Correlating the sampled signal against
// sine and cosine at that exact frequency and integrating over a whole
// number of cycles:
//
//     I = 2/N . SUM v(t).cos(w.t)      Q = 2/N . SUM v(t).sin(w.t)
//     amplitude = sqrt(I^2 + Q^2)      phase = atan2(Q, I)
//
// This is a single-bin DFT evaluated at the drive frequency. Everything not
// at that frequency -- mains hum, 1/f drift, broadband noise, the operator
// moving a lead -- integrates toward zero. The rejection bandwidth is 1/T,
// so a 300 ms window gives roughly 3 Hz of noise bandwidth instead of the
// ADC's full 430 Hz. That is the accuracy win, and it is a large one.
//
// The 300 ms window is chosen deliberately: it is exactly 15 cycles of
// 50 Hz AND 18 cycles of 60 Hz, so both mains standards null out whichever
// country the device is in.
//
// Sampling is NOT uniform -- each ADS1115 single-shot conversion takes a
// slightly different time because of I2C scheduling. That does not matter,
// because every sample carries its own micros() timestamp and the
// correlation uses the real time of each one. A non-uniform DFT is exact
// as long as you know when each sample was taken.
//
// It also gives us PHASE for free, which is what makes membrane
// capacitance measurable at all. See extractTissueRC().
// =====================================================================

// 15 cycles of 50 Hz, 18 of 60 Hz, and a whole number of cycles at every
// frequency in SWEEP_FREQS_HZ.
#define COH_WINDOW_MS            300

// Integration time: measured, not guessed.
//
// The 'acc' console command ran 8 repeats at each window on a fixed resistor,
// twice. Longer was monotonically better in both passes:
//
//     window    pass 1 SD    pass 2 SD    samples
//      100 ms     0.448 %      1.188 %        87
//      200 ms     0.107 %      0.686 %       173
//      300 ms     0.154 %      0.497 %       258
//      500 ms     0.104 %      0.467 %       429
//      800 ms     0.092 %      0.406 %       685
//     1200 ms     0.047 %      0.282 %      1027
//
// Two conclusions came out of that. First, integrating longer genuinely helps
// -- 1200 ms is roughly ten times more repeatable than 100 ms. Second, pass 2
// was four times worse than pass 1 at EVERY window, and the mean walked
// upward about 1.2 % across each two-minute pass, so slow drift (thermal,
// contact, dielectric absorption in the coupling cap) is now the dominant
// error rather than noise. No amount of extra integration fixes that; only
// the auto-zero baseline and trending against the plant's own history do.
//
// Hence two windows rather than one. The live view wants latency and can
// tolerate a few tenths of a percent; calibration capture and the dispersion
// sweep want every digit and happen rarely.

uint32_t cohWindowMs = COH_WINDOW_FAST_MS;

// Runtime-settable measurement parameters. Defaults match what the
// experiments in this file's comments established.
uint32_t cfgDriveHz        = PRECISION_TEST_FREQ_HZ;
uint32_t cfgFastWindowMs   = COH_WINDOW_FAST_MS;
uint32_t cfgPreciseWindowMs= COH_WINDOW_PRECISE_MS;
uint8_t  cfgDwell          = PRECISION_DWELL;
// Replace a reading with a stored calibration value when the two agree.
//
// Measured on a 33 k reference: 17 of 46 readings (37 %) were resolved by
// anchor rather than measured, because the +/-0.75 % snap window is narrower
// than the ~1 % Vpp noise, so readings drift in and out of it at random. On a
// KNOWN resistor that is fine and arguably desirable. On a plant it is not:
// tissue sitting near any calibration point has a third of its readings
// quantised onto that point, which flattens exactly the small slow variation
// the instrument exists to detect -- and it flatters the numbers, pulling the
// apparent error on that test from -1.63 % (computed readings only) to
// -1.02 % (including snaps).
//
// Default ON so an upgrade changes nothing; turn it off for plant monitoring.
bool     cfgAnchorSnap     = true;
uint16_t cfgSweepMinutes   = 10;

void saveManualConfig() {
  if (!nvsLock()) return;
  prefs.begin("plantae_cfg", false);
  prefs.putULong("hz",      cfgDriveHz);
  prefs.putULong("win",     cfgFastWindowMs);
  prefs.putULong("pwin",    cfgPreciseWindowMs);
  prefs.putUChar("dwell",   cfgDwell);
  prefs.putBool("snap",     cfgAnchorSnap);
  prefs.putUShort("sweep",  cfgSweepMinutes);
  prefs.putFloat("ntcb",   cfgNtcBeta);
  prefs.putFloat("ntcr0",  cfgNtcR0);
  prefs.putFloat("ntcs",   cfgNtcSeries);
  prefs.putBool ("ntcfit", cfgTempSensorFitted);
  prefs.putBool ("wsin",   cfgWaveSine);
  prefs.putUInt ("carhz",  cfgCarrierHz);
  prefs.putFloat("tcoef",  tempCoeffPerC);
  // The baseline in particular MUST persist. Session-to-session drift is the
  // failure this exists to correct, so a baseline that reset on every boot
  // would correct only within a session and miss the larger error.
  prefs.putUChar("refn",   driftRefNode);
  prefs.putFloat("refo",   driftRefOhms);
  prefs.putFloat("refb",   driftRefBaseVpp);
  prefs.putULong("refw",   driftRefBaseWindowMs);
  prefs.putInt("tzmin",    cfgTzOffsetMin);
  prefs.end();
  nvsUnlock();
}

// The diurnal history, as one blob per array. Written only when a day closes,
// so this costs a handful of NVS writes per week rather than per reading.
void saveDiurnalHistory() {
  if (!nvsLock()) return;
  prefs.begin("plantae_cfg", false);
  prefs.putBytes("damp",  diurnalAmpHist,    sizeof(diurnalAmpHist));
  prefs.putBytes("dtro",  diurnalTroughHist, sizeof(diurnalTroughHist));
  prefs.putBytes("dcnt",  diurnalHistCount,  sizeof(diurnalHistCount));
  prefs.putBytes("dhed",  diurnalHistHead,   sizeof(diurnalHistHead));
  prefs.end();
  nvsUnlock();
  diurnalHistoryDirty = false;
}

static void loadDiurnalHistory() {
  if (!nvsLock()) return;
  prefs.begin("plantae_cfg", true);
  const bool ok =
    prefs.getBytesLength("damp") == sizeof(diurnalAmpHist) &&
    prefs.getBytesLength("dtro") == sizeof(diurnalTroughHist) &&
    prefs.getBytesLength("dcnt") == sizeof(diurnalHistCount) &&
    prefs.getBytesLength("dhed") == sizeof(diurnalHistHead);
  if (ok) {
    prefs.getBytes("damp", diurnalAmpHist,    sizeof(diurnalAmpHist));
    prefs.getBytes("dtro", diurnalTroughHist, sizeof(diurnalTroughHist));
    prefs.getBytes("dcnt", diurnalHistCount,  sizeof(diurnalHistCount));
    prefs.getBytes("dhed", diurnalHistHead,   sizeof(diurnalHistHead));
  }
  prefs.end();
  nvsUnlock();
  if (!ok) return;   // a size mismatch means a different build wrote it

  // Rebuild the derived numbers from the restored history. The RATIO is NOT
  // restored: it describes the last completed day, and after a reboot there
  // is no last completed day until one closes. Recomputing it from the newest
  // history entry would date-stamp an old day as today.
  for (uint8_t i = 0; i < MAX_PLANTS; ++i) {
    if (diurnalHistCount[i] > DIURNAL_HISTORY_DAYS) diurnalHistCount[i] = 0;
    if (diurnalHistHead[i] >= DIURNAL_HISTORY_DAYS) diurnalHistHead[i] = 0;
    const uint8_t n = diurnalHistCount[i];
    if (n == 0) { diurnalHabitPct[i] = 0.0f; continue; }
    const float med = smallMedian(diurnalAmpHist[i], n);
    diurnalHabitPct[i] = (isfinite(med) && med > 0.0f) ? med : 0.0f;
    diurnalRatio[i]    = 0.0f;
    troughRisePct[i]   = NAN;
  }
}

static void loadManualConfig() {
  if (!nvsLock()) return;
  prefs.begin("plantae_cfg", true);
  cfgDriveHz         = prefs.getULong("hz",   PRECISION_TEST_FREQ_HZ);
  cfgFastWindowMs    = prefs.getULong("win",  COH_WINDOW_FAST_MS);
  cfgPreciseWindowMs = prefs.getULong("pwin", COH_WINDOW_PRECISE_MS);
  cfgDwell           = prefs.getUChar("dwell", PRECISION_DWELL);
  cfgAnchorSnap      = prefs.getBool("snap", true);
  cfgSweepMinutes    = prefs.getUShort("sweep", 10);
  cfgNtcBeta         = prefs.getFloat("ntcb",  3950.0f);
  cfgNtcR0           = prefs.getFloat("ntcr0", 10000.0f);
  cfgNtcSeries       = prefs.getFloat("ntcs",  10000.0f);
  cfgTempSensorFitted = prefs.getBool("ntcfit", false);   // default: not fitted
  cfgWaveSine        = prefs.getBool("wsin", false);      // default: square
  cfgCarrierHz       = prefs.getUInt("carhz", SINE_CARRIER_DEFAULT);
  if (cfgCarrierHz < 20000UL || cfgCarrierHz > 300000UL)
    cfgCarrierHz = SINE_CARRIER_DEFAULT;
  tempCoeffPerC      = prefs.getFloat("tcoef", TEMP_DEFAULT_COEFF_PER_C);
  driftRefNode       = prefs.getUChar("refn", DRIFT_REF_NONE);
  driftRefOhms       = prefs.getFloat("refo", 10000.0f);
  driftRefBaseVpp    = prefs.getFloat("refb", 0.0f);
  driftRefBaseWindowMs = prefs.getULong("refw", 0);
  cfgTzOffsetMin       = prefs.getInt("tzmin", TZ_OFFSET_MIN_DEFAULT);
  prefs.end();
  nvsUnlock();
  // A nonsense offset would silently put every diurnal window in the wrong
  // place, which is worse than having no window at all.
  if (cfgTzOffsetMin < -720 || cfgTzOffsetMin > 840) cfgTzOffsetMin = TZ_OFFSET_MIN_DEFAULT;
  // A stored reference node beyond the compiled channel count would silently
  // disable correction while the UI still claimed it was on.
  if (driftRefNode != DRIFT_REF_NONE && driftRefNode >= MAX_PLANTS)
    driftRefNode = DRIFT_REF_NONE;
  if (!isfinite(driftRefOhms) || driftRefOhms <= 0.0f) driftRefOhms = 10000.0f;
  if (!isfinite(driftRefBaseVpp) || driftRefBaseVpp < 0.0f) driftRefBaseVpp = 0.0f;
  driftGain = 1.0f;   // re-learned from the reference within a few readings
  // Re-clamp in case a previous build stored something out of range.
  if (cfgDriveHz < 10 || cfgDriveHz > 200)            cfgDriveHz = PRECISION_TEST_FREQ_HZ;
  if (cfgFastWindowMs < 50 || cfgFastWindowMs > 3000) cfgFastWindowMs = COH_WINDOW_FAST_MS;
  if (cfgPreciseWindowMs < 100 || cfgPreciseWindowMs > 3000) cfgPreciseWindowMs = COH_WINDOW_PRECISE_MS;
  if (cfgDwell < 1 || cfgDwell > 20)                  cfgDwell = PRECISION_DWELL;
  if (cfgSweepMinutes < 1 || cfgSweepMinutes > 720)   cfgSweepMinutes = 10;

  // Snap both windows to the excitation/mains grid. A stored 333 ms from an
  // older build is silently corrected to 300 rather than carried forward.
  cfgFastWindowMs    = coherentWindowMs(cfgDriveHz, cfgFastWindowMs, nullptr);
  cfgPreciseWindowMs = coherentWindowMs(cfgDriveHz, cfgPreciseWindowMs, nullptr);
  cohWindowMs = cfgFastWindowMs;
}

// How often a node gets a full five-frequency sweep. R, C and dispersion move
// on the timescale of hours; measuring them every cycle would triple the
// latency of the live view for nothing.
#define DISPERSION_INTERVAL_MS   600000UL
#define COH_MAX_SAMPLES         1100
#define COH_MIN_SAMPLES           40
// Odd harmonics fitted alongside the fundamental, and the resulting basis size
// (DC + a cos/sin pair per harmonic).
#define COH_MAX_HARMONICS          6
#define COH_MAX_BASIS             (1 + 2*COH_MAX_HARMONICS)

// Excitation frequencies for the dispersion sweep.
//
// Every one of these completes a whole number of cycles in COH_WINDOW_MS,
// and none is 50 or 60 Hz. The upper end is limited by the ADS1115: at
// 860 SPS the single-shot loop achieves roughly 650 samples/s, so 200 Hz
// leaves only ~3.3 samples per cycle. The firmware measures and reports
// the residual at each frequency so this limit is visible in the data
// rather than assumed.
const uint32_t SWEEP_FREQS_HZ[] = { 30, 70, 100, 140, 200 };
#define SWEEP_FREQ_COUNT (sizeof(SWEEP_FREQS_HZ)/sizeof(SWEEP_FREQS_HZ[0]))
const uint8_t SWEEP_FREQ_N = (uint8_t)SWEEP_FREQ_COUNT;

struct CoherentMeasurement {
  float    ampMv;        // amplitude of the fundamental
  float    vppMv;        // pi/2 * amp: equivalent square-wave peak-to-peak
  float    phaseDeg;     // fundamental phase referred to the drive's own start
  float    residMv;      // RMS of everything the fundamental does NOT explain
  float    sigmaMv;      // standard error on ampMv
  float    mains50Mv;    // energy found in a 50 Hz bin
  float    mains60Mv;    // energy found in a 60 Hz bin
  float    dcMv;         // mean level (amplifier offset + common mode)
  float    actualHz;     // the frequency LEDC really produced
  uint16_t n;            // samples used
  uint32_t windowUs;     // real integration time
  float    sampleHz;     // achieved sample rate
  float    thdPct;       // harmonic content relative to the fundamental
  uint8_t  harmonics;    // how many odd harmonics were fitted
  uint8_t  gainIdx;
  bool     ok;
};

// Most recent coherent result per node, kept for the dispersion sweep and for
// the diagnostics the portal shows.
static CoherentMeasurement cohLast[MAX_PLANTS];

// What frequency did LEDC actually synthesise?
//
// The timer divider is quantised to 1/256 steps, so the realised frequency
// is rarely the requested one. A 0.1 % error costs about 1.5 % of amplitude
// over a 300 ms window as the reference slowly slides out of phase with the
// signal, so the lock-in must correlate against the REAL frequency.
static double ledcActualHz(uint32_t reqHz, uint8_t resBits) {
  if (reqHz == 0) return 0.0;
  const double clk = 80000000.0;
  const double ideal = clk * 256.0 / ((double)reqHz * (double)(1UL << resBits));
  double divq = floor(ideal + 0.5);
  if (divq < 256.0) divq = 256.0;              // divider >= 1.0
  return clk * 256.0 / (divq * (double)(1UL << resBits));
}

// Sample buffers.
//
// static, not stack: 400 samples of int16 + uint32 is 2.4 kB, which would be
// reckless on a 12 kB task stack. Every caller holds hwMutex for the whole
// acquisition, so the two tasks that can reach this code are already mutually
// exclusive and the shared buffer is safe.
static int16_t  cohRaw[COH_MAX_SAMPLES];
static uint32_t cohUs[COH_MAX_SAMPLES];

// Solve A.x = b in place by Gaussian elimination with partial pivoting.
// n is small (<= COH_MAX_BASIS), so this costs microseconds.
static bool solveLinearSystem(double* A, double* b, int n) {
  for (int c = 0; c < n; ++c) {
    int piv = c;
    double best = fabs(A[c*n + c]);
    for (int r = c + 1; r < n; ++r) {
      const double v = fabs(A[r*n + c]);
      if (v > best) { best = v; piv = r; }
    }
    if (best < 1e-12) return false;             // singular / rank deficient
    if (piv != c) {
      for (int k = 0; k < n; ++k) { const double t = A[c*n+k]; A[c*n+k] = A[piv*n+k]; A[piv*n+k] = t; }
      const double t = b[c]; b[c] = b[piv]; b[piv] = t;
    }
    const double d = A[c*n + c];
    for (int r = c + 1; r < n; ++r) {
      const double m = A[r*n + c] / d;
      if (m == 0.0) continue;
      for (int k = c; k < n; ++k) A[r*n + k] -= m * A[c*n + k];
      b[r] -= m * b[c];
    }
  }
  for (int r = n - 1; r >= 0; --r) {
    double s = b[r];
    for (int k = r + 1; k < n; ++k) s -= A[r*n + k] * b[k];
    b[r] = s / A[r*n + r];
  }
  return true;
}

// Scratch for the harmonic fit. static for the same reason as the sample
// buffers: every caller holds hwMutex, and 1.4 kB does not belong on a task
// stack.
static double cohATA[COH_MAX_BASIS * COH_MAX_BASIS];
static double cohATy[COH_MAX_BASIS];
static double cohBasis[COH_MAX_BASIS];

static bool measureCoherent(uint8_t plantIdx, uint32_t freqHz, CoherentMeasurement& m) {
  m = CoherentMeasurement();
  m.ok = false;
  if (!adsConnected || plantIdx >= MAX_PLANTS || freqHz == 0) return false;

  const uint8_t resBits = ledcResolutionFor(freqHz);
  m.actualHz = (float)ledcActualHz(freqHz, resBits);

  // Was the generator already running on this exact channel and frequency?
  // If it was, the coupling network is settled and a short pause is enough.
  // If it was not, the 10 uF cap needs its full time constant before the
  // waveform -- and with it the fitted phase -- stops moving.
  const bool wasSettled = (driveAttachedIdx == plantIdx &&
                           driveAttachedFreq == freqHz && driveAttachOk);
  enablePlantDriveFreq(plantIdx, freqHz);
  const uint32_t driveRef = driveStartUs;    // phase origin: the drive's first edge

  vTaskDelay(pdMS_TO_TICKS(wasSettled ? 25 : PRECISION_CHANNEL_SETTLE_MS));

  int gainIdx = -1;
  if (!precisionGainNeedsProbe(plantIdx)) {
    // Reuse the known-good range. The PGA still needs one throwaway conversion
    // to settle, but that is 1.5 ms against ~87 ms for the full search.
    gainIdx = min<uint8_t>(precisionGainIndex[plantIdx], 5);
    if (!i2cMutex || xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(80)) == pdTRUE) {
      ads.setGain(precisionGainFromIndex((uint8_t)gainIdx));
      (void)ads.readADC_Differential_0_1();
      if (i2cMutex) xSemaphoreGive(i2cMutex);
    } else {
      gainIdx = -1;
    }
  }
  if (gainIdx < 0 && (!i2cMutex || xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(80)) == pdTRUE)) {
    gainIdx = precisionSelectGain(plantIdx, freqHz);
    if (i2cMutex) xSemaphoreGive(i2cMutex);
  }
  if (gainIdx < 0) return false;
  m.gainIdx = (uint8_t)gainIdx;
  const float lsb = precisionMvPerCount((uint8_t)gainIdx);

  const double fAct  = (m.actualHz > 0.0f) ? (double)m.actualHz : (double)freqHz;
  const uint32_t cyc = (uint32_t)max(1.0, floor((double)cohWindowMs * 1e-3 * fAct + 0.5));
  const uint32_t winUs = (uint32_t)(cyc / fAct * 1e6 + 0.5);

  // ---- acquire, CONTINUOUS mode -------------------------------------
  // Single-shot reads rewrite the config register before every conversion,
  // which held the achieved rate to about 560 SPS -- Nyquist 280 Hz, below
  // even the 3rd harmonic of a 100 Hz square. Continuous mode converts
  // free-running at the configured rate and each read is a 2-byte register
  // fetch, so we get the full 860 SPS and Nyquist moves to 430 Hz.
  uint16_t n = 0;
  uint32_t t0 = 0;
  bool held = (!i2cMutex || xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(120)) == pdTRUE);
  if (!held) return false;

  ads.setGain(precisionGainFromIndex((uint8_t)gainIdx));
  ads.setDataRate(RATE_ADS1115_860SPS);
  ads.startADCReading(ADS1X15_REG_CONFIG_MUX_DIFF_0_1, /*continuous=*/true);
  delayMicroseconds(2000);                    // first conversion

  const uint32_t stepUs = 1170;               // just over 1/860 s, so no sample is read twice
  uint32_t nextUs = micros();
  const uint32_t guardStart = millis();
  while (n < COH_MAX_SAMPLES) {
    const uint32_t now = micros();
    if ((int32_t)(now - nextUs) < 0) { continue; }
    nextUs = now + stepUs;
    const int16_t v = ads.getLastConversionResults();
    const uint32_t ts = micros();
    if (n == 0) t0 = ts;
    cohRaw[n] = v;
    cohUs[n]  = ts;
    ++n;
    if ((uint32_t)(ts - t0) >= winUs) break;
    if (millis() - guardStart > (cohWindowMs * 2 + 300)) break;
    if ((n & 31u) == 0) taskYIELD();
  }
  // Back to single-shot so nothing else on the bus sees a free-running ADC.
  ads.setGain(precisionGainFromIndex((uint8_t)gainIdx));
  if (i2cMutex) xSemaphoreGive(i2cMutex);

  disableAllDrives();

  if (n < COH_MIN_SAMPLES) return false;
  m.n = n;
  m.windowUs = cohUs[n-1] - t0;

  // ---- simultaneous fit of the fundamental AND its harmonics ---------
  //
  // The excitation is a SQUARE wave, so a third of its energy sits in odd
  // harmonics. Treating "everything not at f" as noise was wrong: at 30 Hz
  // that residual measured 17.3 % of Vpp against the 21.8 % an ideal square
  // predicts -- it was the harmonics, in full, not interference.
  //
  // Fitting them explicitly does two things. It stops them leaking into the
  // fundamental's bin (non-uniform sampling destroys the exact orthogonality
  // that would otherwise protect it), and it leaves a residual that is
  // genuine noise, so sigma finally means what it claims.
  const double fs = (double)n / ((double)m.windowUs * 1e-6);
  m.sampleHz = (float)fs;
  const double fNyq = 0.45 * fs;

  uint8_t nh = 0;
  uint8_t harmK[COH_MAX_HARMONICS];
  for (uint8_t k = 1; k <= 13 && nh < COH_MAX_HARMONICS; k += 2) {
    if ((double)k * fAct < fNyq) harmK[nh++] = k;
  }
  if (nh == 0) return false;
  const int M = 1 + 2 * (int)nh;              // DC + (cos,sin) per harmonic
  m.harmonics = nh;

  for (int i = 0; i < M * M; ++i) cohATA[i] = 0.0;
  for (int i = 0; i < M; ++i) cohATy[i] = 0.0;

  for (uint16_t i = 0; i < n; ++i) {
    const double t = (double)(int32_t)(cohUs[i] - driveRef) * 1e-6;
    const double v = (double)cohRaw[i] * (double)lsb;
    cohBasis[0] = 1.0;
    for (uint8_t h = 0; h < nh; ++h) {
      const double wk = 2.0 * PI * fAct * (double)harmK[h];
      cohBasis[1 + 2*h] = cos(wk * t);
      cohBasis[2 + 2*h] = sin(wk * t);
    }
    for (int a = 0; a < M; ++a) {
      cohATy[a] += cohBasis[a] * v;
      for (int b = a; b < M; ++b) cohATA[a*M + b] += cohBasis[a] * cohBasis[b];
    }
  }
  for (int a = 1; a < M; ++a) for (int b = 0; b < a; ++b) cohATA[a*M + b] = cohATA[b*M + a];

  if (!solveLinearSystem(cohATA, cohATy, M)) return false;

  const double I = cohATy[1], Q = cohATy[2];
  const double amp = sqrt(I*I + Q*Q);
  m.dcMv     = (float)cohATy[0];
  m.ampMv    = (float)amp;
  m.phaseDeg = (float)(atan2(Q, I) * 180.0 / PI);
  m.vppMv    = (float)(amp * PI / 2.0);

  // Total harmonic distortion, which is a real diagnostic: a clean square
  // through a linear front end sits near 48 %, while a clipping amplifier or
  // a bad contact pushes it somewhere else entirely.
  double harmPow = 0.0;
  for (uint8_t h = 1; h < nh; ++h) {
    const double a2 = cohATy[1 + 2*h], b2 = cohATy[2 + 2*h];
    harmPow += a2*a2 + b2*b2;
  }
  m.thdPct = (amp > 1e-9) ? (float)(100.0 * sqrt(harmPow) / amp) : 0.0f;

  // ---- residual: what the model does NOT explain is now really noise ---
  double ss2 = 0.0;
  for (uint16_t i = 0; i < n; ++i) {
    const double t = (double)(int32_t)(cohUs[i] - driveRef) * 1e-6;
    double fit = cohATy[0];
    for (uint8_t h = 0; h < nh; ++h) {
      const double wk = 2.0 * PI * fAct * (double)harmK[h];
      fit += cohATy[1 + 2*h] * cos(wk * t) + cohATy[2 + 2*h] * sin(wk * t);
    }
    const double d = (double)cohRaw[i] * (double)lsb - fit;
    ss2 += d * d;
  }
  const int dof = max(1, (int)n - M);
  const double resid = sqrt(ss2 / (double)dof);
  m.residMv = (float)resid;
  m.sigmaMv = (float)(resid * sqrt(2.0 / (double)n));

  // ---- mains, measured on the residual so signal cannot masquerade -----
  double c5=0,s5=0,vc5=0,vs5=0,c6=0,s6=0,vc6=0,vs6=0,sv=0;
  const double w50 = 2.0*PI*50.0, w60 = 2.0*PI*60.0;
  for (uint16_t i = 0; i < n; ++i) {
    const double t = (double)(int32_t)(cohUs[i] - driveRef) * 1e-6;
    double fit = cohATy[0];
    for (uint8_t h = 0; h < nh; ++h) {
      const double wk = 2.0 * PI * fAct * (double)harmK[h];
      fit += cohATy[1 + 2*h] * cos(wk * t) + cohATy[2 + 2*h] * sin(wk * t);
    }
    const double r = (double)cohRaw[i] * (double)lsb - fit;
    const double C5=cos(w50*t), S5=sin(w50*t), C6=cos(w60*t), S6=sin(w60*t);
    sv += r; c5+=C5; s5+=S5; vc5+=r*C5; vs5+=r*S5;
    c6+=C6; s6+=S6; vc6+=r*C6; vs6+=r*S6;
  }
  const double N = (double)n, mr = sv / N;
  const double I5 = 2.0*(vc5 - mr*c5)/N, Q5 = 2.0*(vs5 - mr*s5)/N;
  const double I6 = 2.0*(vc6 - mr*c6)/N, Q6 = 2.0*(vs6 - mr*s6)/N;
  m.mains50Mv = (float)sqrt(I5*I5 + Q5*Q5);
  m.mains60Mv = (float)sqrt(I6*I6 + Q6*Q6);

  m.ok = (amp > 0.0) && isfinite(m.ampMv) && isfinite(m.residMv);
  return m.ok;
}

// Backward-compatible wrapper.
//
// Everything upstream -- calibration capture, the resolver, the journal, the
// cloud push -- still speaks in "Vpp in mV" and a noise figure, so the new
// engine is presented in those terms. The noise it reports is now the
// STANDARD ERROR of the amplitude rather than a spread statistic, which is
// both smaller and actually meaningful: it is how far the number would move
// if the measurement were repeated.
float measurePrecisionVpp(uint8_t plantIdx, float& noiseMv, float& qualityPct) {
  noiseMv = 0.0f;
  qualityPct = 0.0f;

  // Guard on the array bound, not on numActivePlants: the signal check has to
  // work on a node before that node has been configured, which is precisely
  // when someone is bringing the analog board up.
  if (!adsConnected || plantIdx >= MAX_PLANTS) return 0.0f;

  CoherentMeasurement m;
  if (!measureCoherent(plantIdx, cfgDriveHz, m)) {
    precisionLastLowMv[plantIdx] = 0.0f;
    precisionLastHighMv[plantIdx] = 0.0f;
    precisionLastSignalMv[plantIdx] = 0.0f;
    precisionLastRawVppCounts[plantIdx] = 0;
    return 0.0f;
  }

  cohLast[plantIdx] = m;

  noiseMv = m.sigmaMv;
  // Quality is now the honest coherent fraction: how much of the captured
  // waveform actually sits at the excitation frequency.
  const float denom = sqrtf(m.ampMv*m.ampMv*0.5f + m.residMv*m.residMv);
  qualityPct = (denom > 1e-6f)
    ? constrain(100.0f * (m.ampMv * 0.70710678f) / denom, 0.0f, 100.0f)
    : 0.0f;

  const float lsb = precisionMvPerCount(m.gainIdx);
  precisionLastSignalMv[plantIdx] = m.vppMv;
  const float rawCounts = lroundf(m.vppMv / lsb);
  precisionLastRawVppCounts[plantIdx] =
    (int16_t)constrain(rawCounts, -32768.0f, 32767.0f);
  precisionLastLowMv[plantIdx]  = m.dcMv - m.vppMv * 0.5f;
  precisionLastHighMv[plantIdx] = m.dcMv + m.vppMv * 0.5f;

  return m.vppMv;
}
// WEIGHTED least-squares fit of y = a*x + b.
//
// The weights matter enormously here and are not cosmetic. An unweighted fit
// in 1/R space is dominated by the smallest reference resistors: at R = 1 Ohm
// the term 1/R is a million times larger than at R = 220 kOhm, so the straight
// line is effectively fitted to the bottom decade alone and the top decades
// come out wildly wrong. Weighting by 1/y^2 converts the objective from
// absolute error to RELATIVE error, which is what matters when readings span
// five decades. (Verified by simulation: unweighted fitting of a full 16-point
// set produced 84 % mean error; weighted produced 0.88 %.)
static bool precisionFitLinear(const float* x, const float* y, const float* w,
                               int n, float& a, float& b) {
  if (n < 2) return false;

  float sw = 0.0f, swx = 0.0f, swy = 0.0f, swxx = 0.0f, swxy = 0.0f;
  for (int i = 0; i < n; ++i) {
    if (!isfinite(x[i]) || !isfinite(y[i])) return false;
    const float wi = w ? w[i] : 1.0f;
    if (!isfinite(wi) || wi <= 0.0f) return false;
    sw += wi;
    swx += wi * x[i];
    swy += wi * y[i];
    swxx += wi * x[i] * x[i];
    swxy += wi * x[i] * y[i];
  }

  const float denom = sw * swxx - swx * swx;
  if (!isfinite(denom) || fabsf(denom) < 1e-30f) return false;

  a = (sw * swxy - swx * swy) / denom;
  b = (swy - a * swx) / sw;
  return isfinite(a) && isfinite(b);
}

// Predict resistance from a measured Vpp using the fitted model.
// Returns -1 when the model is unset or the voltage is outside its valid
// domain (e.g. at or above the divider's asymptote, where R would be
// infinite or negative).

// =====================================================================
// DISPERSION SWEEP  ->  TISSUE RESISTANCE AND MEMBRANE CAPACITANCE
//
// A single-frequency magnitude reading cannot separate "the sap is more
// concentrated" from "the cell membranes have broken down". Both raise
// impedance. Telling them apart is the whole point of measuring a plant
// electrically rather than just poking a moisture probe in the soil, and it
// needs the frequency response, not one number.
//
// The model
// ---------
// To first order a parenchyma sample is a resistance in parallel with a
// capacitance: ion conduction through the apoplast, shunted by the
// dielectric of intact cell membranes.
//
//     |Z(f)| = R / sqrt(1 + (2.pi.f.R.C)^2)
//
// Squaring and inverting turns that into a STRAIGHT LINE in f^2:
//
//     1/|Z|^2  =  1/R^2  +  (2.pi.C)^2 . f^2
//                 ^^^^^^     ^^^^^^^^^
//                 intercept  slope
//
// so R = 1/sqrt(intercept) and C = sqrt(slope)/(2.pi), from an ordinary
// weighted least-squares fit with no iteration. The same fit already used
// for the calibration curve does the work.
//
// The lock-in also hands us PHASE, and for the same model
// phase = -atan(2.pi.f.R.C). That is a completely independent route to C.
// Two estimates that agree are worth far more than one that cannot be
// checked, so both are computed and their agreement is reported.
//
// Getting |Z| in the first place
// ------------------------------
// The front end is a divider, V = K(f).Rx/(Rref+Rx), and K(f) is NOT
// constant: the 10 uF coupling capacitor, the bias network and the
// amplifier all roll off. At 100 Hz the coupling cap alone is 159 ohm
// against the 10 k reference -- 1.6 %, which is the same size as the
// capacitive effect we are trying to measure. Ignoring it would produce a
// confident, entirely fictional capacitance.
//
// So K(f) is measured, once, with a PURE RESISTOR of known value:
//
//     K(f) = V_fixture(f) . (Rref + Rcal) / Rcal
//
// A resistor has no reactance, so anything frequency-dependent in that
// measurement is the instrument, not the sample. Afterwards
//
//     |Z|(f) = Rref . V(f) / (K(f) - V(f))
//
// and the phase reference is subtracted the same way. This is what makes
// the number a measurement instead of a curve-fitting exercise.
//
// Honest limits
// -------------
// 30-200 Hz samples only the very bottom of the beta dispersion. A full
// Cole-Cole characterisation (alpha, tau, R0, Rinf) needs kHz to MHz, which
// the ADS1115's 860 SPS ceiling puts out of reach -- see the note on
// SWEEP_FREQS_HZ. What comes out here is a first-order R and C, useful for
// TRENDING a given plant against its own history, and not to be read as an
// absolute membrane capacitance in farads per square centimetre.
// =====================================================================

// How many times each sweep frequency is measured before the median is taken.
// Five costs about 36 s for the whole sweep against 12 s for one shot, which
// is affordable on something that runs every cfgSweepMinutes (default 10) and
// is the difference between a usable capacitance and noise.
#define SWEEP_REPEATS 5

struct SweepPoint {
  uint32_t freqHz;
  float    vppMv;
  float    phaseDeg;
  float    sigmaMv;
  float    residMv;
  float    mains50Mv;
  float    mains60Mv;
  float    zOhm;        // -1 until the fixture reference exists
  float    spreadPct;   // peak-to-peak of the repeats, as % of the median
  uint8_t  repeats;     // how many of SWEEP_REPEATS actually returned
  bool     ok;
};

// Instrument response is stored as the N-point table further below.

// Latest extraction per node.
float    tissueR[MAX_PLANTS]        = {};   // ohm
float    tissueCnF[MAX_PLANTS]      = {};   // nF, from the magnitude fit
float    tissueCnFPhase[MAX_PLANTS] = {};   // nF, from the phase fit
float    tissueFitR2[MAX_PLANTS]    = {};   // goodness of the 1/|Z|^2 line
float    tissueAgreePct[MAX_PLANTS] = {};   // |Cmag - Cphase| / mean
uint32_t tissueAtMs[MAX_PLANTS]     = {};
// Lowest and highest sweep frequency impedances, and the phase at the primary
// frequency. These are what the novelty detector actually looks at.
float    dispersionLowZ[MAX_PLANTS]  = {};
float    dispersionHighZ[MAX_PLANTS] = {};
float    tissuePhaseDeg[MAX_PLANTS]  = {};
// Sanity band on the tissue phase, and a count of what it refused.
//
// The published value was 150.74 degrees, held constant across every reading.
// At 30 Hz, through plant tissue, measured against the fixture's own phase at
// the same frequency, the difference is small and negative -- a few degrees.
// Beyond +/-90 the load would have to be more reactive than resistive, which
// neither the tissue nor this front end can be at this frequency, so such a
// value means a stale or wrong fixture reference rather than a measurement.
//
// Refuse it. A number that large, once published, is learned by the envelope,
// scored, charted, and eventually believed.
#define TISSUE_PHASE_MAX_DEG   90.0f
uint32_t tissuePhaseRejected[MAX_PLANTS] = {};
float    tissuePhaseLastRejected[MAX_PLANTS] = {NAN, NAN, NAN, NAN};


// N-POINT FIXTURE CALIBRATION
//
// Why a two-point divider was not enough, measured rather than assumed.
// A fixture solved from 10 k and 47 k recovered those two exactly (+0.43 %
// and +0.17 %) and then read a 100 k resistor as 61,893 ohm -- a 38 % error
// that grew with frequency. The cause is not conditioning, it is the model:
// the solve fitted K = 1092 mV, while the front end actually saturates near
// 560 mV (the calibration curve reads 555 mV at 100 k and 550 mV at 330 k
// and is flat). Inverting through an asymptote nearly twice the real one
// drives every answer low. No single divider fits 10 k, 47 k and 100 k at
// once: refitting on 10 k + 100 k instead predicts the 47 k point 12 % low.
//
// So the divider is kept only where it is true -- LOCALLY, between adjacent
// references. Several known resistors are captured across the sweep, and a
// measured Vpp is converted by finding the two stored points that bracket it
// and interpolating between just those. Between neighbours the two-point
// solve is exact, so this is piecewise-exact rather than globally wrong, and
// it makes no assumption about the shape of the response as a whole. It is
// the same strategy the live measurement path already uses, which is why the
// live reading of that 100 k was right (100000 ohm) while the sweep was not.
//
// Interpolation is done in 1/V against 1/R, the coordinates in which a
// divider is a straight line, so a bracketed segment is reproduced exactly.
// Outside the captured span nothing is returned: extrapolation is what
// produced the 38 % error, and a null is more useful than a wrong number.
#define FIXTURE_MAX_POINTS 8
// How far past the end references a reading may sit and still be converted.
#define FIXTURE_EDGE_SLACK 0.04f

float    fixPtOhms [MAX_PLANTS][FIXTURE_MAX_POINTS]                   = {};
float    fixPtVpp  [MAX_PLANTS][FIXTURE_MAX_POINTS][SWEEP_FREQ_COUNT] = {};
float    fixPtPhase[MAX_PLANTS][FIXTURE_MAX_POINTS][SWEEP_FREQ_COUNT] = {};
uint8_t  fixPtCount[MAX_PLANTS]                                       = {};
bool     fixtureSolved[MAX_PLANTS]                                    = {};

static inline bool fixtureHasAny(uint8_t node) {
  return node < MAX_PLANTS && fixPtCount[node] > 0;
}

// At least two points are needed before any impedance can be interpolated.
static void solveFixture(uint8_t node) {
  if (node >= MAX_PLANTS) return;
  fixtureSolved[node] = (fixPtCount[node] >= 2);
}

// Insert a reference, keeping the table sorted by resistance. Re-capturing a
// value already present replaces it rather than adding a near-duplicate,
// because two points at almost the same resistance make the segment between
// them meaningless and would corrupt everything that brackets there.
static bool fixtureAddPoint(uint8_t node, float ohms,
                            const float* vpp, const float* phase) {
  if (node >= MAX_PLANTS || !(ohms > 0.0f)) return false;

  uint8_t at = 0xFF;
  for (uint8_t j = 0; j < fixPtCount[node]; ++j) {
    if (fabsf(fixPtOhms[node][j] - ohms) <= 0.01f * max(ohms, fixPtOhms[node][j])) { at = j; break; }
  }
  if (at == 0xFF) {
    if (fixPtCount[node] >= FIXTURE_MAX_POINTS) return false;
    at = fixPtCount[node];
    // Keep ascending order so the bracket search below can stop early.
    while (at > 0 && fixPtOhms[node][at-1] > ohms) {
      fixPtOhms[node][at] = fixPtOhms[node][at-1];
      for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) {
        fixPtVpp[node][at][i]   = fixPtVpp[node][at-1][i];
        fixPtPhase[node][at][i] = fixPtPhase[node][at-1][i];
      }
      --at;
    }
    fixPtCount[node]++;
  }
  fixPtOhms[node][at] = ohms;
  for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) {
    fixPtVpp[node][at][i]   = vpp[i];
    fixPtPhase[node][at][i] = phase[i];
  }
  solveFixture(node);
  return true;
}

// Would this reference contradict one already stored?
//
// A divider's Vpp rises with resistance. On 30 Sep 2026 a 33 k read BELOW a
// 10 k on a miswired bench, and nothing here objected: fixtureZ() skips a
// segment that is out of order, so the table would have stored it and quietly
// lost range. One of the two captures is wrong, and the firmware cannot know
// which, so the new one is refused and the operator decides.
//
// Judged at the first sweep frequency only. It repeats to about 1 %, where
// the higher ones scatter by several percent and would reject good captures.
// Returns the stored resistance it conflicts with, or 0 when consistent.
static float fixtureOrderConflict(uint8_t node, float ohms, const float* vpp) {
  if (node >= MAX_PLANTS) return 0.0f;
  for (uint8_t j = 0; j < fixPtCount[node]; ++j) {
    const float r = fixPtOhms[node][j];
    if (fabsf(r - ohms) <= 0.01f * max(ohms, r)) continue;   // being replaced
    const float v = fixPtVpp[node][j][0];
    if (!(v > 0.01f)) continue;
    if ((r < ohms) != (v < vpp[0])) return r;
  }
  return 0.0f;
}

// Convert a measured Vpp to impedance at one sweep frequency.
// Returns -1 when the reading falls outside the captured span, or when the
// bracketing points are not usable.
static float fixtureZ(uint8_t node, uint8_t fi, float vppMv) {
  if (node >= MAX_PLANTS || fi >= SWEEP_FREQ_COUNT) return -1.0f;
  if (!(vppMv > 0.0f) || !isfinite(vppMv)) return -1.0f;
  const uint8_t n = fixPtCount[node];
  if (n < 2) return -1.0f;

  // Vpp rises with resistance, so the table is already ordered by Vpp too --
  // except where a capture was disturbed. Walk adjacent pairs and use the
  // first that genuinely brackets the reading and is properly ordered.
  for (uint8_t j = 0; j + 1 < n; ++j) {
    const float Ra = fixPtOhms[node][j],   Rb = fixPtOhms[node][j+1];
    const float Va = fixPtVpp[node][j][fi], Vb = fixPtVpp[node][j+1][fi];
    if (!(Va > 0.01f) || !(Vb > Va)) continue;      // unusable or non-monotonic

    // Bounded tolerance at the two ends of the table.
    //
    // A reading taken ON a captured reference lands a fraction of a percent
    // either side of the stored value, purely from measurement noise. With a
    // strict test that falls outside the span and every frequency returned
    // null even for the very resistor the fixture was built from. So the
    // first and last segments are allowed to reach a little past their end
    // point -- FIXTURE_EDGE_SLACK, a few percent in Vpp, which is the size of
    // the noise and nowhere near the 2x extrapolation that produced the 38 %
    // error. Everything beyond that is still refused.
    const bool firstSeg = (j == 0);
    const bool lastSeg  = (j + 2 == n);
    const float loLim = firstSeg ? Va * (1.0f - FIXTURE_EDGE_SLACK) : Va;
    const float hiLim = lastSeg  ? Vb * (1.0f + FIXTURE_EDGE_SLACK) : Vb;
    if (vppMv < loLim || vppMv > hiLim) continue;   // not in this segment

    // Straight line through (1/Ra,1/Va) and (1/Rb,1/Vb): exact for a divider
    // over the segment, and free of any assumption about the whole curve.
    const float xa = 1.0f / Ra, xb = 1.0f / Rb;
    const float ya = 1.0f / Va, yb = 1.0f / Vb;
    const float dy = ya - yb;
    if (fabsf(dy) < 1e-12f) continue;
    const float x = xb + (xa - xb) * ((1.0f / vppMv) - yb) / dy;
    if (!(x > 0.0f) || !isfinite(x)) continue;
    const float z = 1.0f / x;
    return (isfinite(z) && z > 0.0f) ? z : -1.0f;
  }
  return -1.0f;                                     // outside the captured span
}

// Which sweep slot holds the frequency the live measurement runs at, or -1.
static int fixtureLiveFreqIndex() {
  for (uint8_t k = 0; k < SWEEP_FREQ_COUNT; ++k)
    if ((uint32_t)SWEEP_FREQS_HZ[k] == cfgDriveHz) return (int)k;
  return -1;
}

// The fixture table's two ends at the live frequency: signal and resistance.
// False when the fixture cannot serve the live reading.
bool fixtureLiveSpan(uint8_t node, float& vLo, float& vHi, float& rMin, float& rMax) {
  const int fi = fixtureLiveFreqIndex();
  if (node >= MAX_PLANTS || fi < 0 || fixPtCount[node] < 2) return false;
  const uint8_t n = fixPtCount[node];
  vLo  = fixPtVpp[node][0][fi];
  vHi  = fixPtVpp[node][n - 1][fi];
  rMin = fixPtOhms[node][0];
  rMax = fixPtOhms[node][n - 1];
  return vLo > 0.01f && vHi > vLo;
}

// The fixture's own phase at this frequency, interpolated to wherever the
// reading sits. A resistive reference defines "no lag", so subtracting this
// is what leaves the sample's genuine phase.
static float fixturePhaseAt(uint8_t node, uint8_t fi, float vppMv) {
  if (node >= MAX_PLANTS || fi >= SWEEP_FREQ_COUNT) return NAN;
  const uint8_t n = fixPtCount[node];
  if (n == 0) return NAN;
  if (n == 1) return fixPtPhase[node][0][fi];

  for (uint8_t j = 0; j + 1 < n; ++j) {
    const float Va = fixPtVpp[node][j][fi], Vb = fixPtVpp[node][j+1][fi];
    if (!(Va > 0.01f) || !(Vb > Va)) continue;
    if (vppMv < Va && j != 0) continue;
    if (vppMv > Vb && j + 2 != n) continue;
    const float t = constrain((vppMv - Va) / (Vb - Va), -0.2f, 1.2f);
    // Interpolate as a unit vector: these angles sit near the +/-180 wrap,
    // where a linear blend of -177 and +172 would give roughly zero.
    const float ra = fixPtPhase[node][j][fi]   * (float)PI / 180.0f;
    const float rb = fixPtPhase[node][j+1][fi] * (float)PI / 180.0f;
    const float c = cosf(ra) * (1.0f - t) + cosf(rb) * t;
    const float sN = sinf(ra) * (1.0f - t) + sinf(rb) * t;
    return atan2f(sN, c) * 180.0f / (float)PI;
  }
  // Outside the span: clamp to the nearer end rather than refuse, because the
  // phase reference is a much weaker lever than the magnitude one.
  return (vppMv <= fixPtVpp[node][0][fi]) ? fixPtPhase[node][0][fi]
                                          : fixPtPhase[node][n-1][fi];
}

// Caller must hold hwMutex.
static uint8_t runDispersionSweep(uint8_t plantIdx, SweepPoint* out) {
  // R and C come from small differences between frequencies, so this path
  // always integrates long even when the live loop is running fast.
  PreciseWindow _pw;
  uint8_t good = 0;
  for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) {
    SweepPoint& p = out[i];
    p = SweepPoint();
    p.freqHz = SWEEP_FREQS_HZ[i];
    p.zOhm = -1.0f;

    CoherentMeasurement m;
    // Each frequency needs its own attach, so the coupling network is given
    // time to re-settle before the window opens.
    disableAllDrives();
    vTaskDelay(pdMS_TO_TICKS(40));

    // Throw the first reading away.
    //
    // Measured on hardware: the first acquisition after the generator is
    // (re)attached reports a phase tens of degrees away from every reading
    // after it -- 163 deg against a steady 109 deg -- while its AMPLITUDE is
    // within 1 %. Something in the chain has not reached steady state yet.
    // Amplitude alone would survive that, but R and C are extracted partly
    // FROM the phase, so a sweep that kept the first reading would carry the
    // artefact straight into the capacitance. A discard costs one extra
    // window per frequency on a sweep that runs every ten minutes.
    CoherentMeasurement warmup;
    (void)measureCoherent(plantIdx, p.freqHz, warmup);

    // Repeat each frequency and take the median.
    //
    // Measured on an unchanged 10 k reference, three sweeps over five
    // minutes: 30 Hz repeated to about 1 %, but 70 Hz moved -4.05 %, 200 Hz
    // +4.23 %, and 100 Hz threw a +5 % outlier -- scattering in BOTH
    // directions, so it is noise, not drift.
    //
    // The window is not the cause: at 1200 ms, 200 Hz already integrates 240
    // cycles. The cause is that the excitation is a SQUARE wave. At 200 Hz
    // its third harmonic sits at 600 Hz, above the 430 Hz Nyquist of an
    // 860 SPS ADS1115, and folds back to 260 Hz; the fifth folds to 140 Hz.
    // measureCoherent() only fits harmonics below 0.45*fs, so that folded
    // energy is not in the model at all -- and because the sampling is
    // timestamp-driven rather than exactly uniform, it is not orthogonal to
    // the fundamental either. It therefore leaks into the amplitude by an
    // amount that depends on the phase between the drive and the sample
    // clock, which is what randomises it from run to run.
    //
    // That randomness is what makes averaging work here. A capacitance
    // extracted from 1/|Z|^2 against f^2 is a small difference between
    // frequencies, so several percent of scatter on the high-frequency
    // points is enough to swamp the very quantity being measured.
    float vs[SWEEP_REPEATS], sc[SWEEP_REPEATS], ss[SWEEP_REPEATS];
    float sigAcc = 0.0f, resAcc = 0.0f, m50 = 0.0f, m60 = 0.0f;
    uint8_t got = 0;
    for (uint8_t r = 0; r < SWEEP_REPEATS; ++r) {
      CoherentMeasurement mr;
      if (!measureCoherent(plantIdx, p.freqHz, mr)) continue;
      vs[got] = mr.vppMv;
      // Phase is an angle and these sit right on the wrap: the same 200 Hz
      // point read -177.3 deg and +172.5 deg on consecutive sweeps, which a
      // plain median would average to roughly zero. Accumulate unit vectors
      // and recover the direction instead.
      const float rad = mr.phaseDeg * (float)PI / 180.0f;
      sc[got] = cosf(rad);
      ss[got] = sinf(rad);
      sigAcc += mr.sigmaMv;  resAcc += mr.residMv;
      m50 = max(m50, mr.mains50Mv);  m60 = max(m60, mr.mains60Mv);
      ++got;
    }
    if (got == 0) continue;

    float tmp[SWEEP_REPEATS];
    for (uint8_t k = 0; k < got; ++k) tmp[k] = vs[k];
    sortFloatArray(tmp, got);
    p.vppMv = medianFloat(tmp, got);
    p.spreadPct = (p.vppMv > 0.001f)
                    ? 100.0f * (tmp[got-1] - tmp[0]) / p.vppMv : 0.0f;

    float cAcc = 0.0f, sAcc = 0.0f;
    for (uint8_t k = 0; k < got; ++k) { cAcc += sc[k]; sAcc += ss[k]; }
    p.phaseDeg  = atan2f(sAcc, cAcc) * 180.0f / (float)PI;

    p.sigmaMv   = sigAcc / (float)got;
    p.residMv   = resAcc / (float)got;
    p.mains50Mv = m50;
    p.mains60Mv = m60;
    p.repeats   = got;
    p.ok        = true;
    ++good;

    // Interpolate between the two captured references that bracket this
    // reading. Returns -1 outside the captured span rather than
    // extrapolating, which is what produced the 38 % error at 100 k.
    p.zOhm = fixtureZ(plantIdx, i, p.vppMv * trimGain);
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  disableAllDrives();

  // Publish the dispersion pair: |Z| at the lowest and highest frequency that
  // both resolved. Their ratio is the membrane-integrity indicator.
  float lo = -1.0f, hi = -1.0f;
  for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i)
    if (out[i].ok && out[i].zOhm > 0.0f) { lo = out[i].zOhm; break; }
  for (int i = (int)SWEEP_FREQ_COUNT - 1; i >= 0; --i)
    if (out[i].ok && out[i].zOhm > 0.0f) { hi = out[i].zOhm; break; }
  dispersionLowZ[plantIdx]  = lo;
  dispersionHighZ[plantIdx] = hi;
  for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) {
    if (out[i].ok && out[i].freqHz == cfgDriveHz && fixtureHasAny(plantIdx)) {
      float d = out[i].phaseDeg - fixturePhaseAt(plantIdx, i, out[i].vppMv);
      while (d > 180.0f) d -= 360.0f;
      while (d <= -180.0f) d += 360.0f;
      if (isfinite(d) && fabsf(d) <= TISSUE_PHASE_MAX_DEG) {
        tissuePhaseDeg[plantIdx] = d;
      } else {
        // Keep the last good value out of the way rather than replacing it
        // with nonsense, and record what was refused so the fixture can be
        // fixed instead of the symptom being averaged away.
        tissuePhaseDeg[plantIdx] = NAN;
        tissuePhaseLastRejected[plantIdx] = d;
        if (tissuePhaseRejected[plantIdx] < 0xFFFFFFFFUL) tissuePhaseRejected[plantIdx]++;
      }
    }
  }
  return good;
}

// Fit 1/|Z|^2 = 1/R^2 + (2.pi.C)^2 . f^2 and, separately, phase = -atan(w.R.C).
// =====================================================================
// LAYER PROFILE  --  which part of the tissue the current is flowing through
//
// Frequency decides the path. A cell membrane is a capacitor, so its
// reactance is 1/(2.pi.f.C): enormous at low frequency, smaller as
// frequency rises.
//
//   LOW frequency   the membranes block the way in, so current detours
//                   around the cells through the apoplast -- the cell
//                   walls and the fluid between them. This is the OUTER
//                   path, and its resistance is essentially R-extracellular.
//
//   HIGH frequency  membrane reactance falls and current begins to cross
//                   into the cells, so the measurement now sees the
//                   extracellular and intracellular paths in PARALLEL.
//                   That is the INNER contribution appearing.
//
// The ratio between the two is the useful number. In plant physiology the
// low-over-high resistance ratio is a long-standing vitality index: living
// tissue with intact membranes forces a big detour at low frequency and so
// has a high ratio, while tissue whose membranes have failed conducts the
// same way at every frequency and its ratio collapses toward 1.
//
// HONEST LIMIT. Proper separation of Re and Ri wants the whole beta
// dispersion, kHz into MHz. The ADS1115 tops out at 860 SPS, so this band
// is 30-200 Hz -- the very bottom of that curve. What follows is a real
// measurement of the low-frequency slice and a genuine relative indicator.
// It is NOT a Cole-Cole R0/R-infinity fit and must not be read as one. The
// absolute numbers belong to this fixture; the TREND belongs to the plant.
// =====================================================================
float layerOuterOhm[MAX_PLANTS]  = {};   // |Z| at the lowest sweep frequency
float layerMiddleOhm[MAX_PLANTS] = {};   // |Z| near the primary frequency
float layerInnerOhm[MAX_PLANTS]  = {};   // |Z| at the highest sweep frequency
float layerRatio[MAX_PLANTS]     = {};   // outer / inner   (vitality index)
float layerPenetrationPct[MAX_PLANTS] = {};  // how much the current got in
uint32_t layerAtMs[MAX_PLANTS]   = {};

static void computeLayerProfile(uint8_t node, const SweepPoint* sw, uint8_t n) {
  if (node >= MAX_PLANTS) return;
  layerOuterOhm[node] = layerMiddleOhm[node] = layerInnerOhm[node] = NAN;
  layerRatio[node] = layerPenetrationPct[node] = NAN;

  float lo = NAN, mid = NAN, hi = NAN;
  uint32_t loHz = 0, hiHz = 0;
  for (uint8_t i = 0; i < n; ++i) {
    if (!sw[i].ok || !(sw[i].zOhm > 0.0f)) continue;
    if (!isfinite(lo)) { lo = sw[i].zOhm; loHz = sw[i].freqHz; }
    hi = sw[i].zOhm; hiHz = sw[i].freqHz;
    if (sw[i].freqHz == cfgDriveHz) mid = sw[i].zOhm;
  }
  if (!isfinite(lo) || !isfinite(hi) || loHz == hiHz) return;

  layerOuterOhm[node]  = lo;
  layerMiddleOhm[node] = isfinite(mid) ? mid : lo;
  layerInnerOhm[node]  = hi;

  if (hi > 0.0f) layerRatio[node] = lo / hi;

  // How much of the low-frequency resistance the current managed to bypass
  // by entering the cells. 0 % means the high-frequency path found no way
  // in at all -- either genuinely dead tissue, or a band too narrow to show
  // the effect.
  if (lo > 0.0f && hi <= lo) layerPenetrationPct[node] = 100.0f * (lo - hi) / lo;
  else if (lo > 0.0f)        layerPenetrationPct[node] = 0.0f;

  layerAtMs[node] = millis();
}

// Plain-language reading of the profile, for the crop-facing view.
const char* layerVerdict(uint8_t node) {
  if (node >= MAX_PLANTS || !isfinite(layerRatio[node])) return "not measured yet";
  const float r = layerRatio[node];
  if (r >= 1.35f) return "membranes intact -- current is being forced around the cells";
  if (r >= 1.15f) return "normal for this band";
  if (r >= 1.05f) return "dispersion is weak -- worth watching";
  return "almost no dispersion -- the tissue is conducting like a plain resistor, "
         "which is what damaged or dying cells do";
}

static bool extractTissueRC(uint8_t plantIdx, const SweepPoint* sw, uint8_t n) {
  if (plantIdx >= MAX_PLANTS) return false;
  tissueR[plantIdx] = tissueCnF[plantIdx] = tissueCnFPhase[plantIdx] = NAN;
  tissueFitR2[plantIdx] = tissueAgreePct[plantIdx] = NAN;

  float x[SWEEP_FREQ_COUNT], y[SWEEP_FREQ_COUNT], w[SWEEP_FREQ_COUNT];
  int m = 0;
  for (uint8_t i = 0; i < n; ++i) {
    if (!sw[i].ok || !(sw[i].zOhm > 0.0f) || !isfinite(sw[i].zOhm)) continue;
    const float f = (float)sw[i].freqHz;
    x[m] = f * f;
    y[m] = 1.0f / (sw[i].zOhm * sw[i].zOhm);
    // Weight by how well that frequency was actually measured: a point whose
    // residual swamped its amplitude should not steer the fit.
    const float snr = (sw[i].sigmaMv > 1e-9f) ? (sw[i].vppMv / sw[i].sigmaMv) : 1.0f;
    w[m] = max(snr * snr, 1e-3f);
    ++m;
  }
  if (m < 3) return false;               // two points cannot show curvature

  float slope = 0.0f, intercept = 0.0f;
  if (!precisionFitLinear(x, y, w, m, slope, intercept)) return false;
  if (!(intercept > 0.0f)) return false;  // implies a negative or infinite R

  const float R = 1.0f / sqrtf(intercept);
  if (!isfinite(R) || R <= 0.0f) return false;
  tissueR[plantIdx] = R;

  // A negative slope means the sample looked MORE conductive at high
  // frequency than the model allows -- noise, not capacitance. Report zero
  // rather than an imaginary farad.
  const float C = (slope > 0.0f) ? (sqrtf(slope) / (2.0f * (float)PI)) : 0.0f;
  tissueCnF[plantIdx] = C * 1e9f;

  // Coefficient of determination on the linearised fit.
  float ybar = 0.0f;
  for (int i = 0; i < m; ++i) ybar += y[i];
  ybar /= (float)m;
  float ssRes = 0.0f, ssTot = 0.0f;
  for (int i = 0; i < m; ++i) {
    const float pred = slope * x[i] + intercept;
    ssRes += (y[i]-pred)*(y[i]-pred);
    ssTot += (y[i]-ybar)*(y[i]-ybar);
  }
  tissueFitR2[plantIdx] = (ssTot > 0.0f) ? (1.0f - ssRes/ssTot) : NAN;

  // ---- independent estimate from phase ------------------------------
  // tan(-phase) = 2.pi.f.R.C  ->  a line through the origin in f.
  double num = 0.0, den = 0.0;
  int mp = 0;
  for (uint8_t i = 0; i < n; ++i) {
    if (!sw[i].ok || !fixtureHasAny(plantIdx)) continue;
    const float dPhase = sw[i].phaseDeg - fixturePhaseAt(plantIdx, i, sw[i].vppMv);
    // Unwrap into (-180, 180]; a resistive fixture defines zero.
    float d = dPhase;
    while (d > 180.0f)  d -= 360.0f;
    while (d <= -180.0f) d += 360.0f;
    if (!(d < 0.0f) || d < -80.0f) continue;   // must lag, and not absurdly
    const double t = tan((double)(-d) * PI / 180.0);
    const double f = (double)sw[i].freqHz;
    num += t * f;  den += f * f;               // least squares through origin
    ++mp;
  }
  if (mp >= 2 && den > 0.0 && R > 0.0f) {
    const double k = num / den;                // k = 2.pi.R.C
    const double Cp = k / (2.0 * PI * (double)R);
    if (Cp > 0.0 && isfinite(Cp)) tissueCnFPhase[plantIdx] = (float)(Cp * 1e9);
  }

  if (isfinite(tissueCnF[plantIdx]) && isfinite(tissueCnFPhase[plantIdx])) {
    const float mean = 0.5f * (tissueCnF[plantIdx] + tissueCnFPhase[plantIdx]);
    if (mean > 1e-6f)
      tissueAgreePct[plantIdx] =
        100.0f * fabsf(tissueCnF[plantIdx] - tissueCnFPhase[plantIdx]) / mean;
  }

  tissueAtMs[plantIdx] = millis();
  return true;
}

// ---- fixture (instrument response) persistence -----------------------
void saveTrim() {
  if (!nvsLock()) return;
  prefs.begin("plantae_trim", false);
  prefs.putFloat("g", trimGain);
  prefs.putFloat("r", trimRefOhms);
  prefs.end();
  nvsUnlock();
}
static void loadTrim() {
  if (!nvsLock()) return;
  prefs.begin("plantae_trim", true);
  trimGain    = prefs.getFloat("g", 1.0f);
  trimRefOhms = prefs.getFloat("r", 0.0f);
  prefs.end();
  nvsUnlock();
  if (!isfinite(trimGain) || trimGain < TRIM_GAIN_MIN || trimGain > TRIM_GAIN_MAX) trimGain = 1.0f;
}

static void saveFixture(uint8_t node) {
  // A trim belongs to the calibration it was measured against. Any change to
  // the stored references makes it meaningless, so it is dropped.
  if (trimGain != 1.0f) { trimGain = 1.0f; trimRefOhms = 0.0f; saveTrim(); }
  if (!nvsLock()) return;
  prefs.begin("fixt", false);
  char k[16];
  snprintf(k, sizeof(k), "n%u", node);
  prefs.putUChar(k, fixPtCount[node]);
  for (uint8_t j = 0; j < fixPtCount[node]; ++j) {
    snprintf(k, sizeof(k), "o%u_%u", node, j);
    prefs.putFloat(k, fixPtOhms[node][j]);
    // One blob per point rather than a key per frequency: NVS keys are capped
    // at 15 characters and 8 points x 5 frequencies x 2 quantities would not
    // fit a readable naming scheme.
    snprintf(k, sizeof(k), "v%u_%u", node, j);
    prefs.putBytes(k, fixPtVpp[node][j], sizeof(float) * SWEEP_FREQ_COUNT);
    snprintf(k, sizeof(k), "p%u_%u", node, j);
    prefs.putBytes(k, fixPtPhase[node][j], sizeof(float) * SWEEP_FREQ_COUNT);
  }
  prefs.end();
  nvsUnlock();
}

static void loadFixtures() {
  if (!nvsLock()) return;
  prefs.begin("fixt", true);
  char k[16];
  for (uint8_t n = 0; n < MAX_PLANTS; ++n) {
    fixPtCount[n] = 0;
    snprintf(k, sizeof(k), "n%u", n);
    uint8_t cnt = prefs.getUChar(k, 0);
    if (cnt > FIXTURE_MAX_POINTS) cnt = FIXTURE_MAX_POINTS;
    for (uint8_t j = 0; j < cnt; ++j) {
      snprintf(k, sizeof(k), "o%u_%u", n, j);
      const float ohms = prefs.getFloat(k, 0.0f);
      if (!(ohms > 0.0f)) continue;
      float vv[SWEEP_FREQ_COUNT] = {}, pp[SWEEP_FREQ_COUNT] = {};
      snprintf(k, sizeof(k), "v%u_%u", n, j);
      prefs.getBytes(k, vv, sizeof(vv));
      snprintf(k, sizeof(k), "p%u_%u", n, j);
      prefs.getBytes(k, pp, sizeof(pp));
      bool any = false;
      for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) if (vv[i] > 0.01f) any = true;
      if (!any) continue;
      fixtureAddPoint(n, ohms, vv, pp);
    }
    solveFixture(n);
  }
  prefs.end();
  nvsUnlock();
}

// Characterise the fixture against a known resistor, over the web.
//
// This is what unlocks membrane capacitance. The sweep measures Vpp at five
// frequencies, but Vpp is not impedance: turning one into the other needs the
// instrument's own transfer function K(f) and series resistance Rs(f). With a
// single reference those can only be separated by ASSUMING Rs = AFE_RREF_OHMS,
// and a real captured curve implied an effective Rs nearer 19 k against a
// compiled 10 k -- an error that lands directly in every absolute |Z|, and
// from there in R and C. Two references make the divider
//
//     1/V = (Rs/K).(1/R) + 1/K
//
// a straight line through two known points, so K and Rs both fall out exactly,
// per frequency, with nothing assumed.
//
// Existed only as the serial verbs 'fix' and 'fix2', hardcoded to node 0, so
// in practice nobody could run it and the fixture was never characterised --
// which is why extractTissueRC() never ran and cm was always null.
void handleFixtureCapture() {
  sendLocalApiHeaders();

  int node = server.hasArg("node") ? server.arg("node").toInt() : 0;
  const float ohms = server.hasArg("ohms") ? server.arg("ohms").toFloat() : 0.0f;

  if (node < 0 || node >= MAX_PLANTS) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"node out of range\"}");
    return;
  }
  // Clearing is part of this endpoint because a table that cannot be emptied
  // traps a bad capture permanently, and a wrong reference is worse than none.
  if (server.hasArg("clear")) {
    fixPtCount[node] = 0;
    solveFixture((uint8_t)node);
    saveFixture((uint8_t)node);
    server.send(200, "application/json",
      "{\"ok\":true,\"cleared\":true,\"points\":0}");
    return;
  }
  if (!(ohms > 0.0f) || ohms > 1e7f) {
    server.send(400, "application/json",
      "{\"ok\":false,\"error\":\"give the reference resistor's true value in ohms\"}");
    return;
  }
  if (fixPtCount[node] >= FIXTURE_MAX_POINTS) {
    server.send(409, "application/json",
      "{\"ok\":false,\"error\":\"the fixture table is full -- clear it before capturing more\"}");
    return;
  }
  if (!adsConnected) {
    server.send(503, "application/json", "{\"ok\":false,\"error\":\"ADS1115 not detected\"}");
    return;
  }
  if (!hwAcquire(25000)) {
    server.send(503, "application/json",
      "{\"ok\":false,\"error\":\"the acquisition task did not release the hardware in time\"}");
    return;
  }

  precisionCalibrationInProgress = true;
  SweepPoint sw[SWEEP_FREQ_COUNT];
  hwMarkChannelDisturbed((uint8_t)node);   /* recovery after this sweep is not publishable */
  const uint8_t got = runDispersionSweep((uint8_t)node, sw);
  precisionCalibrationInProgress = false;
  lastDrivenChannel = 0xFF;
  driftMarkDisturbed();
  hwRelease();

  if (got < SWEEP_FREQ_COUNT) {
    String e = "{\"ok\":false,\"error\":\"only " + String((int)got) + " of " +
               String((int)SWEEP_FREQ_COUNT) +
               " frequencies returned a usable signal -- check the resistor is on this node\"}";
    server.send(422, "application/json", e);
    return;
  }

  float vv[SWEEP_FREQ_COUNT], pp[SWEEP_FREQ_COUNT];
  for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) { vv[i] = sw[i].vppMv; pp[i] = sw[i].phaseDeg; }
  const float clash = fixtureOrderConflict((uint8_t)node, ohms, vv);
  if (clash > 0.0f) {
    String e = "{\"ok\":false,\"error\":\"not stored: this reads " + String(vv[0], 1) +
               " mV, on the wrong side of the stored " + String(clash, 0) +
               " ohm reference -- a larger resistor must read higher. Check the resistor and"
               " the wiring, or clear the references if the stored one is the bad capture\"}";
    server.send(422, "application/json", e);
    return;
  }
  if (!fixtureAddPoint((uint8_t)node, ohms, vv, pp)) {
    server.send(500, "application/json",
      "{\"ok\":false,\"error\":\"could not store the reference\"}");
    return;
  }
  saveFixture((uint8_t)node);

  String j = "{\"ok\":true,\"node\":" + String(node);
  j += ",\"ohms\":" + String(ohms, 1);
  j += ",\"points\":" + String((int)fixPtCount[node]);
  j += ",\"solved\":" + String(fixtureSolved[node] ? "true" : "false");
  j += ",\"span_min\":" + String(fixPtOhms[node][0], 1);
  j += ",\"span_max\":" + String(fixPtOhms[node][fixPtCount[node]-1], 1);
  j += ",\"captured\":[";
  for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) {
    if (i) j += ',';
    j += "{\"hz\":" + String(SWEEP_FREQS_HZ[i]);
    j += ",\"vpp\":" + String(sw[i].vppMv, 3);
    j += ",\"phase\":" + String(sw[i].phaseDeg, 2);
    j += ",\"spread_pct\":" + String(sw[i].spreadPct, 2);
    j += "}";
  }
  j += "]}";
  server.send(200, "application/json", j);
}

// Current fixture / membrane state for a node, so the UI can show progress
// through what is inherently a multi-step, resistor-swapping procedure.
// Calibration backup. One line per reference: ohms;vpp per frequency;phase
// per frequency. Plain text so it can be read, kept and diffed.
// The signal the stored calibration expects for a given resistance, at one
// sweep frequency. 0 when the resistance is outside the captured span.
static float fixtureExpectedVpp(uint8_t node, uint8_t fi, float ohms) {
  if (node >= MAX_PLANTS || fi >= SWEEP_FREQ_COUNT || !(ohms > 0.0f)) return 0.0f;
  const uint8_t n = fixPtCount[node];
  for (uint8_t j = 0; j + 1 < n; ++j) {
    const float Ra = fixPtOhms[node][j],    Rb = fixPtOhms[node][j+1];
    const float Va = fixPtVpp[node][j][fi], Vb = fixPtVpp[node][j+1][fi];
    if (!(Va > 0.01f) || !(Vb > Va) || !(Rb > Ra)) continue;
    if (ohms < Ra || ohms > Rb) continue;
    const float xa = 1.0f / Ra, xb = 1.0f / Rb;
    const float ya = 1.0f / Va, yb = 1.0f / Vb;
    const float y = yb + (ya - yb) * ((1.0f / ohms) - xb) / (xa - xb);
    return (y > 0.0f && isfinite(y)) ? 1.0f / y : 0.0f;
  }
  return 0.0f;
}

// /trim?ohms=68000   measure the resistor on the probes and set the trim
// /trim?clear=1      back to no trim
// /trim              report
void handleTrim() {
  sendLocalApiHeaders();
  const uint8_t node = 0;
  if (server.hasArg("clear")) {
    trimGain = 1.0f; trimRefOhms = 0.0f; trimSetAtMs = 0;
    saveTrim();
    server.send(200, "application/json", "{\"ok\":true,\"gain\":1.00000,\"trim_pct\":0.000}");
    return;
  }
  if (!server.hasArg("ohms")) {
    String j = "{\"ok\":true,\"gain\":" + String(trimGain, 5);
    j += ",\"trim_pct\":" + String((trimGain - 1.0f) * 100.0f, 3);
    j += ",\"ref_ohms\":" + String(trimRefOhms, 1);
    j += "}";
    server.send(200, "application/json", j);
    return;
  }
  const float ohms = server.arg("ohms").toFloat();
  const int fi = fixtureLiveFreqIndex();
  if (!fixtureSolved[node] || fi < 0) {
    server.send(409, "application/json",
      "{\"ok\":false,\"error\":\"there is no stored calibration to trim against\"}");
    return;
  }
  const float expect = fixtureExpectedVpp(node, (uint8_t)fi, ohms);
  if (!(expect > 0.0f)) {
    server.send(422, "application/json",
      "{\"ok\":false,\"error\":\"that resistance is outside the calibrated range\"}");
    return;
  }
  if (trimRingCount < TRIM_RING_N) {
    server.send(409, "application/json",
      "{\"ok\":false,\"error\":\"not enough readings yet, leave the resistor on for 20 seconds and try again\"}");
    return;
  }
  float obs[TRIM_RING_N];
  for (uint8_t i = 0; i < TRIM_RING_N; ++i) obs[i] = trimRing[i];
  const uint8_t got = TRIM_RING_N;
  sortFloatArray(obs, got);
  const float med = medianFloat(obs, got);
  // Middle half only, so one disturbed reading does not decide the answer.
  const float spreadPct = 100.0f * (obs[(got * 3) / 4] - obs[got / 4]) / max(med, 0.001f);
  if (spreadPct > 0.5f) {
    server.send(409, "application/json",
      "{\"ok\":false,\"error\":\"the reading is not steady yet, leave the resistor on for 20 seconds and try again\"}");
    return;
  }
  const float g = expect / med;
  // A factor this far from 1 is not drift. It is the wrong resistor, a loose
  // clip, or a value typed wrongly, and scaling every reading by it would
  // hide the fault.
  if (!isfinite(g) || g < TRIM_GAIN_MIN || g > TRIM_GAIN_MAX) {
    String j = "{\"ok\":false,\"error\":\"the signal is " + String((med / expect - 1.0f) * 100.0f, 1) +
               " % away from what the calibration expects for that resistor, too far to be drift. Check the resistor value and the clips, or recalibrate.\"}";
    server.send(422, "application/json", j);
    return;
  }
  trimGain = g; trimRefOhms = ohms; trimSetAtMs = millis();
  saveTrim();
  String j = "{\"ok\":true,\"gain\":" + String(g, 5);
  j += ",\"trim_pct\":" + String((g - 1.0f) * 100.0f, 3);
  j += ",\"ref_ohms\":" + String(ohms, 1);
  j += ",\"measured_vpp\":" + String(med, 3);
  j += ",\"expected_vpp\":" + String(expect, 3);
  j += ",\"samples\":" + String((int)got);
  j += ",\"spread_pct\":" + String(spreadPct, 3);
  j += "}";
  server.send(200, "application/json", j);
}

void handleFixtureExport() {
  sendLocalApiHeaders();
  int node = server.hasArg("node") ? server.arg("node").toInt() : 0;
  if (node < 0 || node >= MAX_PLANTS) node = 0;
  String out = "plantae-fixture v1 node=" + String(node) + " freqs=";
  for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) { if (i) out += ","; out += String((unsigned)SWEEP_FREQS_HZ[i]); }
  out += "\n";
  for (uint8_t j = 0; j < fixPtCount[node]; ++j) {
    out += String(fixPtOhms[node][j], 1) + ";";
    for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) { if (i) out += ","; out += String(fixPtVpp[node][j][i], 4); }
    out += ";";
    for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) { if (i) out += ","; out += String(fixPtPhase[node][j][i], 4); }
    out += "\n";
  }
  server.sendHeader("Content-Disposition", "attachment; filename=plantae-calibration.txt");
  server.send(200, "text/plain", out);
}

// Restore a backup made by handleFixtureExport(). Nothing is changed unless
// the whole file is acceptable: same frequency list, at least two references,
// resistance and signal both strictly rising. A file that fails any of these
// came from a different build or a damaged capture, and would silently
// mis-scale every reading.
void handleFixtureRestore() {
  sendLocalApiHeaders();
  const String body = server.arg("plain");
  int pos = body.indexOf('\n');
  if (pos < 0) { server.send(400, "application/json", "{\"ok\":false,\"error\":\"that file is empty\"}"); return; }
  const String head = body.substring(0, pos);
  String want = "freqs=";
  for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) { if (i) want += ","; want += String((unsigned)SWEEP_FREQS_HZ[i]); }
  if (!head.startsWith("plantae-fixture v1 ") || !head.endsWith(want)) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"not a Plantae calibration backup for this firmware's frequencies\"}");
    return;
  }
  int node = 0;
  { int k = head.indexOf("node="); if (k >= 0) node = head.substring(k + 5).toInt(); }
  if (node < 0 || node >= MAX_PLANTS) node = 0;

  float ro[FIXTURE_MAX_POINTS] = {};
  float rv[FIXTURE_MAX_POINTS][SWEEP_FREQ_COUNT] = {};
  float rp[FIXTURE_MAX_POINTS][SWEEP_FREQ_COUNT] = {};
  uint8_t cnt = 0;
  bool bad = false;
  while (pos >= 0 && pos + 1 < (int)body.length() && !bad) {
    int nl = body.indexOf('\n', pos + 1);
    String line = (nl < 0) ? body.substring(pos + 1) : body.substring(pos + 1, nl);
    pos = nl;
    line.trim();
    if (!line.length()) continue;
    if (cnt >= FIXTURE_MAX_POINTS) { bad = true; break; }
    const int a = line.indexOf(';'), b = line.indexOf(';', a + 1);
    if (a < 0 || b < 0) { bad = true; break; }
    ro[cnt] = line.substring(0, a).toFloat();
    String vs = line.substring(a + 1, b), ps = line.substring(b + 1);
    for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) {
      int c = vs.indexOf(',');
      rv[cnt][i] = (c < 0 ? vs : vs.substring(0, c)).toFloat();
      vs = (c < 0) ? String("") : vs.substring(c + 1);
      c = ps.indexOf(',');
      rp[cnt][i] = (c < 0 ? ps : ps.substring(0, c)).toFloat();
      ps = (c < 0) ? String("") : ps.substring(c + 1);
      if (!(rv[cnt][i] > 0.01f) || !isfinite(rv[cnt][i]) || !isfinite(rp[cnt][i])) bad = true;
    }
    if (!(ro[cnt] > 0.0f)) bad = true;
    if (cnt > 0 && (!(ro[cnt] > ro[cnt - 1]) || !(rv[cnt][0] > rv[cnt - 1][0]))) bad = true;
    ++cnt;
  }
  if (bad || cnt < 2) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"the backup is damaged or out of order, so nothing was changed\"}");
    return;
  }
  if (!hwAcquire(4000)) {
    server.send(503, "application/json", "{\"ok\":false,\"error\":\"the instrument was busy; try again in a few seconds\"}");
    return;
  }
  fixPtCount[node] = cnt;
  for (uint8_t j = 0; j < cnt; ++j) {
    fixPtOhms[node][j] = ro[j];
    for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) { fixPtVpp[node][j][i] = rv[j][i]; fixPtPhase[node][j][i] = rp[j][i]; }
  }
  solveFixture(node);
  hwRelease();
  saveFixture(node);
  server.send(200, "application/json", "{\"ok\":true,\"points\":" + String((int)cnt) + "}");
}

void handleFixtureStatus() {
  sendLocalApiHeaders();
  int node = server.hasArg("node") ? server.arg("node").toInt() : 0;
  if (node < 0 || node >= MAX_PLANTS) node = 0;

  String j = "{\"ok\":true,\"node\":" + String(node);
  j += ",\"points\":" + String((int)fixPtCount[node]);
  j += ",\"max_points\":" + String((int)FIXTURE_MAX_POINTS);
  j += ",\"solved\":" + String(fixtureSolved[node] ? "true" : "false");
  // The captured span IS the range over which an answer can be trusted, so it
  // is reported rather than left for the operator to infer. Outside it the
  // sweep returns null by design.
  j += ",\"span_min\":" + String(fixPtCount[node] ? fixPtOhms[node][0] : 0.0f, 1);
  j += ",\"span_max\":" + String(fixPtCount[node] ? fixPtOhms[node][fixPtCount[node]-1] : 0.0f, 1);
  j += ",\"refs\":[";
  for (uint8_t k = 0; k < fixPtCount[node]; ++k) { if (k) j += ','; j += String(fixPtOhms[node][k], 1); }
  j += "]";
  j += ",\"sweep_minutes\":" + String(cfgSweepMinutes);
  j += ",\"cm_nf\":";       j += (isfinite(tissueCnF[node]) && tissueCnF[node] > 0.0f) ? String(tissueCnF[node], 3) : String("null");
  j += ",\"cm_phase_nf\":"; j += (isfinite(tissueCnFPhase[node]) && tissueCnFPhase[node] > 0.0f) ? String(tissueCnFPhase[node], 3) : String("null");
  j += ",\"agree_pct\":";   j += isfinite(tissueAgreePct[node]) ? String(tissueAgreePct[node], 1) : String("null");
  j += ",\"fit_r2\":";      j += isfinite(tissueFitR2[node]) ? String(tissueFitR2[node], 4) : String("null");
  j += ",\"tissue_r\":";    j += (isfinite(tissueR[node]) && tissueR[node] > 0.0f) ? String(tissueR[node], 1) : String("null");
  j += ",\"sweep_age_ms\":" + String(tissueAtMs[node] ? (millis() - tissueAtMs[node]) : 0UL);
  j += ",\"freqs\":[";
  for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) { if (i) j += ','; j += String(SWEEP_FREQS_HZ[i]); }
  j += "]}";
  server.send(200, "application/json", j);
}

// Run the sweep and extraction NOW, rather than waiting for the next
// scheduled one. Without this, a user who has just finished a two-resistor
// fixture capture would sit in front of a dashboard still showing "null" for
// up to cfgSweepMinutes and reasonably conclude it had not worked.
void handleSweepNow() {
  sendLocalApiHeaders();
  int node = server.hasArg("node") ? server.arg("node").toInt() : 0;
  if (node < 0 || node >= MAX_PLANTS) node = 0;

  if (!adsConnected) {
    server.send(503, "application/json", "{\"ok\":false,\"error\":\"ADS1115 not detected\"}");
    return;
  }
  if (!fixtureSolved[node]) {
    server.send(409, "application/json",
      "{\"ok\":false,\"error\":\"characterise the fixture first -- capture at least two known resistors\"}");
    return;
  }
  if (!hwAcquire(25000)) {
    server.send(503, "application/json",
      "{\"ok\":false,\"error\":\"the acquisition task did not release the hardware in time\"}");
    return;
  }

  precisionCalibrationInProgress = true;
  SweepPoint sw[SWEEP_FREQ_COUNT];
  hwMarkChannelDisturbed((uint8_t)node);   /* recovery after this sweep is not publishable */
  runDispersionSweep((uint8_t)node, sw);
  const bool ok = extractTissueRC((uint8_t)node, sw, SWEEP_FREQ_COUNT);
  computeLayerProfile((uint8_t)node, sw, SWEEP_FREQ_COUNT);
  precisionCalibrationInProgress = false;
  lastDrivenChannel = 0xFF;
  driftMarkDisturbed();
  hwRelease();

  if (measurementMutex &&
      xSemaphoreTake(measurementMutex, pdMS_TO_TICKS(MEASUREMENT_SNAPSHOT_WAIT_MS)) == pdTRUE) {
    PlantChannel& ps = plants[node];
    ps.membraneCapCm_nF = (isfinite(tissueCnF[node]) && tissueCnF[node] > 0.0f) ? tissueCnF[node] : 0.0f;
    ps.phaseAngleDeg    = isfinite(tissuePhaseDeg[node]) ? tissuePhaseDeg[node] : 0.0f;
    ps.dispersionRatio  = (isfinite(dispersionLowZ[node]) && dispersionLowZ[node] > 0.0f &&
                           isfinite(dispersionHighZ[node]) && dispersionHighZ[node] > 0.0f)
                            ? (dispersionLowZ[node] / dispersionHighZ[node]) : 0.0f;
    xSemaphoreGive(measurementMutex);
  }

  String j = "{\"ok\":" + String(ok ? "true" : "false") + ",\"node\":" + String(node);
  j += ",\"cm_nf\":";       j += (isfinite(tissueCnF[node]) && tissueCnF[node] > 0.0f) ? String(tissueCnF[node], 3) : String("null");
  j += ",\"cm_phase_nf\":"; j += (isfinite(tissueCnFPhase[node]) && tissueCnFPhase[node] > 0.0f) ? String(tissueCnFPhase[node], 3) : String("null");
  j += ",\"tissue_r\":";    j += (isfinite(tissueR[node]) && tissueR[node] > 0.0f) ? String(tissueR[node], 1) : String("null");
  j += ",\"fit_r2\":";      j += isfinite(tissueFitR2[node]) ? String(tissueFitR2[node], 4) : String("null");
  j += ",\"agree_pct\":";   j += isfinite(tissueAgreePct[node]) ? String(tissueAgreePct[node], 1) : String("null");
  j += ",\"points\":[";
  for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) {
    if (i) j += ',';
    j += "{\"hz\":" + String(SWEEP_FREQS_HZ[i]);
    j += ",\"vpp\":" + String(sw[i].vppMv, 3);
    j += ",\"z\":"; j += (sw[i].zOhm > 0.0f) ? String(sw[i].zOhm, 1) : String("null");
    j += ",\"phase\":" + String(sw[i].phaseDeg, 2);
    j += ",\"spread_pct\":" + String(sw[i].spreadPct, 2);
    j += ",\"repeats\":" + String((int)sw[i].repeats);
    j += ",\"ok\":" + String(sw[i].ok ? "true" : "false");
    j += "}";
  }
  j += "]}";
  server.send(200, "application/json", j);
}


// =====================================================================
// ON-DEVICE LEARNING  ("what is normal for THIS plant?")
//
// A note on what this is and is not.
//
// A supervised disease classifier needs labelled examples: hundreds of
// plants with a confirmed diagnosis and their impedance history. That data
// does not exist for this instrument yet, and a neural net shipped without
// it would output confident nonsense. So this layer does two honest things
// instead:
//
//   1. UNSUPERVISED NOVELTY DETECTION. Every plant becomes its own training
//      set. The device learns the running mean and variance of each feature
//      while the plant is healthy, then scores how far the present reading
//      sits from that envelope. This needs no labels, adapts to the species,
//      the electrode placement and the local climate, and is the standard
//      approach for condition monitoring where faults are rare.
//
//   2. PHYSICS-GROUNDED DIFFERENTIAL DIAGNOSIS. The direction the features
//      move in is not arbitrary -- it follows from what the tissue is doing
//      electrically. Those rules are written out below, each with its
//      mechanism, so they can be checked rather than believed.
//
// The feature vector is also pushed to the cloud with every reading, which
// is what makes a real supervised model possible LATER: once enough plants
// have been observed through a confirmed disease, these same features are
// the training set, and the learned weights can come back down as a
// firmware update or a cloud command.
//
// Welford's algorithm is used for the running statistics because the naive
// "sum of squares minus square of sum" loses catastrophic precision in
// float32 once the mean is large compared to the variance -- which is
// exactly this situation, since impedance sits around 10^4 ohm and we care
// about a 1 % change.
// =====================================================================

// Features, all expressed as departures from the plant's own baseline so
// they are comparable between species, electrodes and climates.
enum {
  FEAT_LOG_R = 0,     // log10(R / R_base)     bulk conduction
  FEAT_LOG_R_FLEET,   // the same rise with the fleet common mode removed
  FEAT_LOG_C,         // log10(C / C_base)     membrane capacitance
  FEAT_DISPERSION,    // log10(|Z|low / |Z|high)  membrane integrity
  FEAT_PHASE,         // phase angle at the primary frequency, degrees
  FEAT_SOIL,          // soil moisture, 0..1  (skipped when no probe)
  FEAT_DIURNAL,       // where in the day/night cycle this sits
  FEAT_COUNT
};

static const char* FEATURE_NAMES[FEAT_COUNT] = {
  "log_r", "log_r_fleet", "log_c", "dispersion", "phase", "soil", "diurnal"
};

// Which features are SCORED for novelty, as opposed to merely recorded.
//
// Time of day is a COVARIATE, not an anomaly. cos(2*pi*h/24) sweeps its whole
// range every day by definition, so scoring it means the model reports
// "unusual" because time passed -- which is exactly what happened in the
// field: novelty climbed 82 -> 117 over three hours and never came back.
// It stays in the published vector, because a supervised model later will
// want to condition on it; it is simply never judged.
// Which features come from the DISPERSION SWEEP rather than from the reading.
//
// The sweep runs every cfgSweepMinutes (10 min by default); mlObserve() runs
// on every reading (~2.6 s). Folding an unchanged sweep value into Welford on
// every reading counts one measurement about two hundred times, which drives
// its variance to zero -- the collapsed-variance hazard behind the runaway
// novelty score -- and weights a single sweep as if it were a whole afternoon
// of evidence.
//
// Measured on the device: FEAT_PHASE sat at exactly 150.7409 for n = 101
// consecutive samples with a variance of zero, all from one sweep.
static const bool FEATURE_FROM_SWEEP[FEAT_COUNT] = {
  false,   // log_r        -- every reading
  false,   // log_r_fleet  -- every reading
  true,    // log_c        -- sweep
  true,    // dispersion   -- sweep
  true,    // phase        -- sweep
  false,   // soil         -- every reading
  false    // diurnal      -- every reading
};

static const bool FEATURE_SCORED[FEAT_COUNT] = {
  true,    // log_r
  true,    // log_r_fleet
  true,    // log_c
  true,    // dispersion
  true,    // phase
  true,    // soil
  false    // diurnal -- recorded, never scored
};

struct FeatureStats {          // Welford running mean/variance
  float mean;
  float m2;
  uint32_t n;
  // Observations refused because this feature looked anomalous. Counted
  // separately BECAUSE it must advance while n does not -- keying the slow
  // lane on n would deadlock: n stops, n % ML_SLOW_LANE stays constant, and
  // a non-zero remainder means the feature never learns again.
  uint32_t skips;
};

FeatureStats featStats[MAX_PLANTS][FEAT_COUNT] = {};
float        featLast[MAX_PLANTS][FEAT_COUNT]  = {};
bool         featValid[MAX_PLANTS][FEAT_COUNT] = {};
// Is this value NEW since the model last learned from it? Only used to gate
// the Welford update -- reporting and scoring still use featValid, so a
// diagnosis does not flicker between sweeps.
bool         featFresh[MAX_PLANTS][FEAT_COUNT] = {};
float        featLearnedVal[MAX_PLANTS][FEAT_COUNT] = {};
bool         featLearnedAny[MAX_PLANTS][FEAT_COUNT] = {};
uint32_t     featObservedAtMs[MAX_PLANTS][FEAT_COUNT] = {};   // when it last changed
float        noveltyScore[MAX_PLANTS]          = {};   // 0 = typical
uint8_t      noveltyCount[MAX_PLANTS]          = {};   // features contributing
// Per-feature z-scores, published so a runaway score can be diagnosed at all.
// Without these the only visible number was the aggregate, and a novelty of
// 117 gave no clue which feature produced it.
float        featZ[MAX_PLANTS][FEAT_COUNT]     = {};   // clamped, as scored
float        featZRaw[MAX_PLANTS][FEAT_COUNT]  = {};   // before the clamp
// -1 means nothing has been scored yet. Zero-initialising would make index 0
// ("log_r") look like the worst feature before a single observation.
int8_t       mlWorstFeat[MAX_PLANTS]           = {-1, -1, -1, -1};
float        mlWorstZ[MAX_PLANTS]              = {NAN, NAN, NAN, NAN};
uint32_t     mlSamples[MAX_PLANTS]             = {};

// How many observations before the envelope is trusted. Below this the
// score is reported as "still learning" rather than as a number, because a
// variance estimated from five points is not a variance.
// Learning is suspended once a reading looks abnormal, so a slow failure
// cannot quietly become the new normal.
// A feature that looks anomalous should not teach the model that its own
// anomaly is normal -- that was the point of the original freeze. But the
// original froze EVERY feature whenever ANY one exceeded 3 sigma, and since
// the statistics then stopped updating, the z-score could never come back
// down. It was a one-way latch: observed in the field with ml_samples stuck
// at 691 for three hours while novelty climbed to 117.
//
// Two changes. The freeze is now PER FEATURE, so one badly-behaved feature
// cannot stop the others learning. And it is a slow lane rather than a stop:
// an anomalous feature still folds in one sample in ML_SLOW_LANE, so a
// genuine regime change is followed eventually instead of never.
#define ML_FREEZE_Z    3.0f
#define ML_SLOW_LANE   20      // anomalous feature learns at 1/20 rate

// No single feature may dominate the aggregate without bound. A variance
// estimated over a window where the feature happened to be nearly constant
// is tiny, and everything afterwards divides by it. The raw value is kept
// for diagnosis; the clamped one is what is scored.
#define ML_MAX_Z       12.0f

static void mlUpdate(FeatureStats& s, float x, bool learn) {
  if (!isfinite(x)) return;
  if (!learn) return;
  if (s.n == 0xFFFFFFFFUL) return;
  s.n++;
  const float d = x - s.mean;
  s.mean += d / (float)s.n;
  s.m2   += d * (x - s.mean);
}

static float mlSigma(const FeatureStats& s) {
  if (s.n < 4) return NAN;
  const float var = s.m2 / (float)(s.n - 1);
  return (var > 0.0f) ? sqrtf(var) : NAN;
}

// Recompute the fleet common mode and every plant's share of it. Cheap
// enough (a handful of logs and an insertion sort of at most MAX_PLANTS
// values) to run on every accepted reading, which keeps it in step with the
// baselines it is built from. Declared next to the ML observer because that
// is its only consumer, but the storage lives with the other trend state.
static void fleetUpdate() {
  float   dev[MAX_PLANTS];
  uint8_t members[MAX_PLANTS];
  uint8_t n = 0;
  const uint32_t now   = millis();
  const uint8_t  count = min<uint8_t>(numActivePlants, MAX_PLANTS);

  for (uint8_t i = 0; i < count; ++i) {
    if (i == driftRefNode) continue;                       // a resistor has no weather
    if (!(plants[i].filteredZ > 0.0f)) continue;           // sentinel or no reading
    if (!(baselineZ[i] > 0.0f)) continue;
    if (baselineCount[i] < BASELINE_MIN_SAMPLES) continue; // baseline not yet meaningful
    if (precisionLastMeasureMs[i] == 0) continue;
    if ((uint32_t)(now - precisionLastMeasureMs[i]) > FLEET_STALE_MS) continue;
    // Departure in log space, for the same reason the baseline is kept there.
    dev[n]     = log10f(plants[i].filteredZ / baselineZ[i]);
    members[n] = i;
    ++n;
  }

  fleetQuorum = n;
  for (uint8_t i = 0; i < MAX_PLANTS; ++i) fleetRelValid[i] = false;

  if (n < FLEET_MIN_QUORUM) {
    // Not enough plants to tell a plant from an afternoon. Publish nothing.
    fleetCommonPct = NAN;
    return;
  }

  const float med = smallMedian(dev, n);
  if (!isfinite(med)) { fleetCommonPct = NAN; return; }

  fleetCommonPct = (powf(10.0f, med) - 1.0f) * 100.0f;
  for (uint8_t k = 0; k < n; ++k) {
    const uint8_t i  = members[k];
    fleetRelPct[i]   = (powf(10.0f, dev[k] - med) - 1.0f) * 100.0f;
    fleetRelValid[i] = true;
  }
}

// Build this reading's feature vector, score it, then learn from it.
static void mlObserve(uint8_t idx) {
  if (idx >= MAX_PLANTS) return;

  for (uint8_t i = 0; i < FEAT_COUNT; ++i) featValid[idx][i] = false;

  // --- resistance, relative to the plant's own slow baseline -----------
  const float z = plants[idx].filteredZ;
  if (z > 0.0f && baselineZ[idx] > 0.0f) {
    featLast[idx][FEAT_LOG_R] = log10f(z / baselineZ[idx]);
    featValid[idx][FEAT_LOG_R] = true;
  }

  // --- the same rise, with the fleet common mode removed ---------------
  //
  // On a multi-plant device this is the more informative of the two, because
  // a hot afternoon moves every plant and this one does not see it. The raw
  // feature above is kept alongside it rather than replaced: when the fleet
  // falls below quorum the raw figure is all there is, and keeping both also
  // makes the difference between them visible in the published vector.
  fleetUpdate();
  if (fleetRelValid[idx]) {
    featLast[idx][FEAT_LOG_R_FLEET] = log10f(1.0f + fleetRelPct[idx] / 100.0f);
    featValid[idx][FEAT_LOG_R_FLEET] = true;
  }

  // --- membrane capacitance -------------------------------------------
  if (isfinite(tissueCnF[idx]) && tissueCnF[idx] > 0.0f) {
    // No separate C baseline is kept: the Welford mean below IS the
    // baseline, so the raw log is the right thing to feed it.
    featLast[idx][FEAT_LOG_C] = log10f(tissueCnF[idx]);
    featValid[idx][FEAT_LOG_C] = true;
  }

  // --- dispersion: the single most diagnostic number ------------------
  //
  // Intact cell membranes are capacitors, so healthy tissue conducts
  // noticeably better at high frequency than at low. Tissue whose membranes
  // have lost integrity -- rot, freeze damage, late-stage wilt -- behaves
  // like a plain resistor and its dispersion collapses toward zero. This is
  // measurable BEFORE the plant looks wrong, which is the entire point.
  if (dispersionLowZ[idx] > 0.0f && dispersionHighZ[idx] > 0.0f) {
    featLast[idx][FEAT_DISPERSION] = log10f(dispersionLowZ[idx] / dispersionHighZ[idx]);
    featValid[idx][FEAT_DISPERSION] = true;
  }

  if (isfinite(tissuePhaseDeg[idx])) {
    featLast[idx][FEAT_PHASE] = tissuePhaseDeg[idx];
    featValid[idx][FEAT_PHASE] = true;
  }

  if (soilSensorPresent && currentSoilPercent >= 0) {
    featLast[idx][FEAT_SOIL] = currentSoilPercent / 100.0f;
    featValid[idx][FEAT_SOIL] = true;
  }

  if (networkTimeValid) {
    const time_t now = time(nullptr);
    const float hour = (float)((now % 86400L) / 3600.0);
    // Encoded as a cosine so 23:00 and 01:00 are neighbours rather than
    // being 22 hours apart, which a raw hour number would claim.
    featLast[idx][FEAT_DIURNAL] = cosf(2.0f * (float)PI * hour / 24.0f);
    featValid[idx][FEAT_DIURNAL] = true;
  }

  // --- freshness ---------------------------------------------------------
  //
  // A reading-rate feature is fresh every time. A sweep-derived one is fresh
  // only when its value has actually moved, which is once per sweep. Keyed on
  // the value rather than on tissueAtMs because that timestamp is set by
  // extractTissueRC() while the phase is set by runDispersionSweep() -- the
  // two can diverge when the RC fit fails.
  for (uint8_t i = 0; i < FEAT_COUNT; ++i) {
    if (!featValid[idx][i]) { featFresh[idx][i] = false; continue; }
    if (!FEATURE_FROM_SWEEP[i]) { featFresh[idx][i] = true; continue; }
    const bool changed = !featLearnedAny[idx][i] ||
                         (featLearnedVal[idx][i] != featLast[idx][i]);
    featFresh[idx][i] = changed;
    if (changed) {
      featLearnedVal[idx][i] = featLast[idx][i];
      featLearnedAny[idx][i] = true;
      featObservedAtMs[idx][i] = millis();
    }
  }

  // --- score against the learned envelope ------------------------------
  //
  // Each feature is scored independently, clamped, and its z published. The
  // clamp matters: a variance estimated over a stretch where the feature
  // happened to sit still is tiny, and every later reading divides by it.
  float sumSq = 0.0f;
  uint8_t k = 0;
  float   worstAbs  = 0.0f;
  int8_t  worstIdx  = -1;
  float   worstRaw  = NAN;
  bool    anomalous[FEAT_COUNT];

  for (uint8_t i = 0; i < FEAT_COUNT; ++i) {
    anomalous[i]     = false;
    featZ[idx][i]    = NAN;
    featZRaw[idx][i] = NAN;

    if (!featValid[idx][i]) continue;
    const FeatureStats& s = featStats[idx][i];
    if (s.n < ML_MIN_LEARN) continue;
    const float sd = mlSigma(s);
    if (!isfinite(sd) || sd <= 1e-6f) continue;

    const float raw = (featLast[idx][i] - s.mean) / sd;
    if (!isfinite(raw)) continue;
    featZRaw[idx][i] = raw;

    // A feature past the freeze threshold must not teach the model that its
    // own excursion is ordinary -- but it drops to the slow lane rather than
    // stopping, so a real regime change is followed eventually.
    anomalous[i] = (fabsf(raw) > ML_FREEZE_Z);

    const float zsc = constrain(raw, -ML_MAX_Z, ML_MAX_Z);
    featZ[idx][i] = zsc;

    // Only SCORED features reach the aggregate. Time of day is recorded and
    // never judged; see FEATURE_SCORED.
    if (!FEATURE_SCORED[i]) continue;

    sumSq += zsc * zsc;
    if (fabsf(zsc) > worstAbs) { worstAbs = fabsf(zsc); worstIdx = (int8_t)i; worstRaw = raw; }
    ++k;
  }

  noveltyCount[idx] = k;
  noveltyScore[idx] = (k > 0) ? sqrtf(sumSq / (float)k) : NAN;
  mlWorstFeat[idx]  = worstIdx;
  mlWorstZ[idx]     = worstRaw;

  // --- learn ------------------------------------------------------------
  //
  // Per feature, not globally. The old code took one decision for the whole
  // vector, so a single runaway feature stopped every other feature learning
  // as well -- and because nothing could then update, nothing could recover.
  for (uint8_t i = 0; i < FEAT_COUNT; ++i) {
    // Not fresh means this exact value has already been folded in. A sweep
    // feature therefore contributes one sample per sweep, which is how many
    // measurements it actually represents.
    if (!featValid[idx][i] || !featFresh[idx][i]) continue;
    bool learnThis = true;
    if (anomalous[i]) {
      // Slow lane: one refused sample in ML_SLOW_LANE is folded in anyway,
      // so a genuine regime change is followed instead of never.
      FeatureStats& fs = featStats[idx][i];
      if (fs.skips < 0xFFFFFFFFUL) fs.skips++;
      learnThis = ((fs.skips % (uint32_t)ML_SLOW_LANE) == 0);
    }
    mlUpdate(featStats[idx][i], featLast[idx][i], learnThis);
  }

  // Counts observations, which is what "still learning" in the UI means.
  if (mlSamples[idx] < 0xFFFFFFFFUL) mlSamples[idx]++;
}

const char* mlWorstFeatureName(uint8_t n) {
  if (n >= MAX_PLANTS) return nullptr;
  const int8_t w = mlWorstFeat[n];
  if (w < 0 || w >= (int8_t)FEAT_COUNT) return nullptr;
  return FEATURE_NAMES[w];
}
float mlWorstZOf(uint8_t n) {
  return (n < MAX_PLANTS) ? mlWorstZ[n] : NAN;
}

// The per-feature detail, as JSON. This is what was missing when the score
// ran away in the field: only the aggregate was published, so a novelty of
// 117 gave no indication of which feature produced it.
static String mlFeaturesJson(uint8_t n) {
  String j = "[";
  if (n >= MAX_PLANTS) return j + "]";
  for (uint8_t i = 0; i < FEAT_COUNT; ++i) {
    if (i) j += ',';
    const FeatureStats& s = featStats[n][i];
    const float sd = mlSigma(s);
    j += "{\"name\":\"" + String(FEATURE_NAMES[i]) + "\"";
    j += ",\"scored\":" + String(FEATURE_SCORED[i] ? "true" : "false");
    j += ",\"valid\":"  + String(featValid[n][i] ? "true" : "false");
    j += ",\"n\":" + String(s.n);
    j += ",\"skips\":" + String(s.skips);
    j += ",\"from_sweep\":" + String(FEATURE_FROM_SWEEP[i] ? "true" : "false");
    j += ",\"fresh\":" + String(featFresh[n][i] ? "true" : "false");
    j += ",\"age_ms\":";
    j += featObservedAtMs[n][i] ? String((uint32_t)(millis() - featObservedAtMs[n][i]))
                                : String("null");
    j += ",\"value\":"; j += featValid[n][i] && isfinite(featLast[n][i])
                                ? String(featLast[n][i], 5) : String("null");
    j += ",\"mean\":";  j += (s.n > 0 && isfinite(s.mean)) ? String(s.mean, 5) : String("null");
    j += ",\"sd\":";    j += isfinite(sd) ? String(sd, 6) : String("null");
    j += ",\"z\":";     j += isfinite(featZ[n][i]) ? String(featZ[n][i], 3) : String("null");
    j += ",\"z_raw\":"; j += isfinite(featZRaw[n][i]) ? String(featZRaw[n][i], 3) : String("null");
    j += ",\"clamped\":" + String((isfinite(featZRaw[n][i]) &&
                                     fabsf(featZRaw[n][i]) > ML_MAX_Z) ? "true" : "false");
    j += "}";
  }
  j += "]";
  return j;
}

// ---------------------------------------------------------------------
// DIFFERENTIAL DIAGNOSIS
//
// Each rule states the mechanism it relies on. None of this is fitted; it
// is what the electrical model of plant tissue predicts, and it is written
// so a plant physiologist could disagree with a specific line.
// ---------------------------------------------------------------------
enum {
  DX_NONE = 0,
  DX_LEARNING,
  DX_HEALTHY,
  DX_WATER_DEFICIT,
  DX_ROOT_FAILURE,
  DX_MEMBRANE_LOSS,
  DX_MACERATION,
  DX_RECOVERY_LOSS,
  DX_CONTACT_FAULT,
  DX_UNUSUAL
};

uint8_t  plantDx[MAX_PLANTS]      = {};
float    plantDxConf[MAX_PLANTS]  = {};

const char* dxName(uint8_t d) {
  switch (d) {
    case DX_LEARNING:      return "learning";
    case DX_HEALTHY:       return "healthy";
    case DX_WATER_DEFICIT: return "water_deficit";
    case DX_ROOT_FAILURE:  return "root_failure";
    case DX_MEMBRANE_LOSS: return "membrane_loss";
    case DX_MACERATION:    return "maceration";
    case DX_RECOVERY_LOSS: return "recovery_loss";
    case DX_CONTACT_FAULT: return "contact_fault";
    case DX_UNUSUAL:       return "unusual";
    default:               return "none";
  }
}

const char* dxExplain(uint8_t d) {
  switch (d) {
    case DX_LEARNING:
      return "Still learning this plant's normal range. Readings are being "
             "recorded but not yet judged.";
    case DX_HEALTHY:
      return "Impedance, membrane capacitance and frequency dispersion are all "
             "within this plant's own established range.";
    case DX_WATER_DEFICIT:
      return "Impedance is rising while membrane capacitance and dispersion hold "
             "steady, and the soil is dry. Fewer free ions in the sap, membranes "
             "intact: the plant is thirsty, not sick. Water it and the impedance "
             "should fall back within hours.";
    case DX_ROOT_FAILURE:
      return "Impedance is rising WHILE THE SOIL IS WET. Water is available and "
             "the plant is not taking it up, which points below ground rather "
             "than at the leaves: root rot, collar rot or vascular occlusion. "
             "This is the signature that soil moisture alone can never show.";
    case DX_MEMBRANE_LOSS:
      return "Frequency dispersion is collapsing: the tissue is starting to "
             "conduct as a plain resistor rather than as cells with intact "
             "membranes. This precedes visible wilting and is consistent with "
             "cold injury, late-stage infection or the onset of necrosis.";
    case DX_RECOVERY_LOSS:
      return "The daily impedance swing has collapsed, or the night-time low "
             "is ratcheting upward. A healthy plant loses turgor through the "
             "day and gets it back overnight; this one is no longer fully "
             "recovering. The daytime reading can still look ordinary while "
             "this is happening, which is why it is worth watching -- but it "
             "needs several clean days before it means anything.";
    case DX_MACERATION:
      return "Impedance and capacitance are BOTH falling. Cell contents are "
             "leaking into the apoplast, which raises conductivity while "
             "destroying the membrane capacitance. Typical of soft rot.";
    case DX_CONTACT_FAULT:
      return "The measurement itself is unreliable: contact quality or "
             "electrode drift is out of range. Re-seat the probes before "
             "trusting any diagnosis.";
    case DX_UNUSUAL:
      return "Readings are outside this plant's learned envelope but do not "
             "match a recognised pattern. Worth a look.";
    default: return "";
  }
}

static void mlDiagnose(uint8_t idx) {
  if (idx >= MAX_PLANTS) return;
  plantDx[idx] = DX_NONE;
  plantDxConf[idx] = 0.0f;

  // A bad electrode mimics every disease there is. Rule it out first.
  if (isfinite(contactQualityPct[idx]) && contactQualityPct[idx] < 45.0f) {
    plantDx[idx] = DX_CONTACT_FAULT;
    plantDxConf[idx] = 90.0f;
    return;
  }

  if (mlSamples[idx] < ML_MIN_LEARN) {
    plantDx[idx] = DX_LEARNING;
    plantDxConf[idx] = 100.0f * (float)mlSamples[idx] / (float)ML_MIN_LEARN;
    return;
  }

  // Diurnal recovery is tested BEFORE the novelty gate on purpose. A plant
  // that has stopped recovering overnight can still read entirely ordinary in
  // the afternoon -- that is exactly what makes the rhythm worth measuring,
  // and a "healthy" verdict issued in front of it would hide the finding.
  // Several accepted days are required first: one collapsed swing is weather.
  if (diurnalReady(idx)) {
    const float ratio = diurnalRatio[idx];
    if (diurnalHabitPct[idx] > 0.0f && ratio > 0.0f && ratio < DIURNAL_COLLAPSE_RATIO) {
      plantDx[idx] = DX_RECOVERY_LOSS;
      plantDxConf[idx] = constrain(
        100.0f * (1.0f - ratio / DIURNAL_COLLAPSE_RATIO), 20.0f, 95.0f);
      return;
    }
    // The trough is the recovered state, so a trough that keeps climbing is a
    // plant that starts each day further behind than the last.
    if (isfinite(troughRisePct[idx]) && troughRisePct[idx] > DIURNAL_TROUGH_RISE_PCT) {
      plantDx[idx] = DX_RECOVERY_LOSS;
      plantDxConf[idx] = constrain(
        100.0f * troughRisePct[idx] / (3.0f * DIURNAL_TROUGH_RISE_PCT), 20.0f, 95.0f);
      return;
    }
  }

  const float nv = noveltyScore[idx];
  if (!isfinite(nv)) { plantDx[idx] = DX_LEARNING; return; }
  if (nv < 1.6f) { plantDx[idx] = DX_HEALTHY; plantDxConf[idx] = 100.0f * (1.0f - nv/1.6f); return; }

  // Direction of travel for each feature, in sigma.
  auto zOf = [&](uint8_t f) -> float {
    if (!featValid[idx][f]) return NAN;
    const FeatureStats& s = featStats[idx][f];
    if (s.n < ML_MIN_LEARN) return NAN;
    const float sd = mlSigma(s);
    if (!isfinite(sd) || sd <= 1e-6f) return NAN;
    return (featLast[idx][f] - s.mean) / sd;
  };

  // Prefer the fleet-normalised rise wherever there is a fleet: a hot
  // afternoon lifts every plant, and only the normalised figure can tell that
  // apart from one plant in trouble. Below quorum there is no fleet, and the
  // raw departure from baseline is the honest fallback rather than a gap.
  const float zRfleet = zOf(FEAT_LOG_R_FLEET);
  const float zRraw   = zOf(FEAT_LOG_R);
  const float zR    = isfinite(zRfleet) ? zRfleet : zRraw;
  const float zC    = zOf(FEAT_LOG_C);
  const float zDisp = zOf(FEAT_DISPERSION);
  const bool  probe = soilSensorPresent && currentSoilPercent >= 0;
  const bool  wet   = probe ? (currentSoilPercent >= 55) : (soilAnswerFresh() && soilAnswer == 2);
  const bool  dry   = probe ? (currentSoilPercent < 35)  : (soilAnswerFresh() && soilAnswer == 1);

  const float conf = constrain(100.0f * (nv - 1.6f) / 2.4f, 10.0f, 99.0f);

  // Membranes failing: dispersion collapse is the earliest hard evidence.
  if (isfinite(zDisp) && zDisp < -2.0f) {
    plantDx[idx] = DX_MEMBRANE_LOSS; plantDxConf[idx] = conf; return;
  }
  // Contents leaking out: conductivity up AND capacitance down together.
  if (isfinite(zR) && isfinite(zC) && zR < -1.5f && zC < -1.5f) {
    plantDx[idx] = DX_MACERATION; plantDxConf[idx] = conf; return;
  }
  // Impedance climbing. Which way it is read depends entirely on the soil.
  if (isfinite(zR) && zR > 1.8f) {
    if (wet)      { plantDx[idx] = DX_ROOT_FAILURE;  plantDxConf[idx] = conf; return; }
    if (dry)      { plantDx[idx] = DX_WATER_DEFICIT; plantDxConf[idx] = conf; return; }
    // No usable soil reading: cannot separate the two, so say so rather
    // than guessing at the one that matters most.
    plantDx[idx] = DX_UNUSUAL; plantDxConf[idx] = conf * 0.6f; return;
  }
  plantDx[idx] = DX_UNUSUAL;
  plantDxConf[idx] = conf * 0.6f;
}

static void saveStatusRef() {
  if (!nvsLock()) return;
  prefs.begin("plantae_ref", false);
  for (uint8_t i = 0; i < MAX_PLANTS; ++i) {
    char k[8];
    snprintf(k, sizeof(k), "r%u", i); prefs.putFloat(k, statusRefRaw[i]);
    snprintf(k, sizeof(k), "c%u", i); prefs.putFloat(k, statusRefComp[i]);
  }
  prefs.end();
  nvsUnlock();
}
// The learned model survives restarts: saved at most once an hour.
static uint32_t aiSavedMs = 0;
static void aiMaybeSave(bool force = false) {
  if (!aiDirty || (!force && aiSavedMs && millis() - aiSavedMs < 3600000UL)) return;
  if (!nvsLock()) return;
  prefs.begin("plantae_ai", false);
  for (uint8_t i = 0; i < MAX_PLANTS; ++i) {
    char k[8]; snprintf(k, sizeof(k), "m%u", i);
    prefs.putBytes(k, aiModel[i], sizeof(aiModel[i]));
  }
  prefs.end();
  nvsUnlock();
  aiDirty = false; aiSavedMs = millis();
}
static void aiLoad() {
  if (!nvsLock()) return;
  prefs.begin("plantae_ai", true);
  for (uint8_t i = 0; i < MAX_PLANTS; ++i) {
    char k[8]; snprintf(k, sizeof(k), "m%u", i);
    if (prefs.getBytesLength(k) == sizeof(aiModel[i])) prefs.getBytes(k, aiModel[i], sizeof(aiModel[i]));
  }
  prefs.end();
  nvsUnlock();
}
static void aiReset(uint8_t idx) {
  if (idx >= MAX_PLANTS) return;
  memset(aiModel[idx], 0, sizeof(aiModel[idx]));
  aiHistN[idx] = 0; aiScore[idx] = NAN; aiDirty = true;
  aiMaybeSave(true);
}

static void loadStatusRef() {
  if (!nvsLock()) return;
  prefs.begin("plantae_ref", true);
  for (uint8_t i = 0; i < MAX_PLANTS; ++i) {
    char k[8];
    snprintf(k, sizeof(k), "r%u", i); statusRefRaw[i]  = prefs.getFloat(k, 0.0f);
    snprintf(k, sizeof(k), "c%u", i); statusRefComp[i] = prefs.getFloat(k, 0.0f);
    if (!isfinite(statusRefRaw[i])  || statusRefRaw[i]  < 0.0f) statusRefRaw[i]  = 0.0f;
    if (!isfinite(statusRefComp[i]) || statusRefComp[i] < 0.0f) statusRefComp[i] = 0.0f;
  }
  prefs.end();
  nvsUnlock();
}

// --- automatic watering ---------------------------------------------------
//
// A relay or MOSFET module on PUMP_GPIO switches a small pump or valve. OFF
// unless the grower turns it on. It waters only when node 1's status is
// "thirsty" or "drought", and those two words are only ever reached with dry
// soil confirmed by a probe or by the grower -- an overwatered plant also
// reads high, and watering that one would make it worse.
//
// Limits, because an unattended pump is how a bench gets flooded:
//   * one run is 1-30 s, then the pin is forced off from loop();
//   * at least pumpGapMin between runs, counted from boot too, so a board
//     stuck in a reboot loop cannot water on every restart;
//   * at most pumpMaxDay runs in any 24 h of uptime;
//   * when the dry soil was the grower's word (no probe), that answer is
//     cleared after one watering: the soil is no longer known to be dry.
#define PUMP_GPIO 5
bool          pumpEnabled   = false;
bool          pumpActiveLow = false;
uint16_t      pumpRunSec    = 5;
uint16_t      pumpGapMin    = 60;
uint8_t       pumpMaxDay    = 4;
bool          pumpOn        = false;
unsigned long pumpOnAtMs    = 0;
unsigned long pumpLastRunMs = 0;      // set at boot: the gap applies from power-up
bool          pumpEverRan   = false;
unsigned long pumpDayStartMs = 0;
uint8_t       pumpDayCount  = 0;
unsigned long pumpLastCheckMs = 0;
char          pumpLastWhy[24] = "never";

static void pumpWrite(bool on) {
  digitalWrite(PUMP_GPIO, (on != pumpActiveLow) ? HIGH : LOW);
  pumpOn = on;
}
static void pumpClamp() {
  pumpRunSec = constrain(pumpRunSec, (uint16_t)1, (uint16_t)30);
  pumpGapMin = constrain(pumpGapMin, (uint16_t)10, (uint16_t)1440);
  pumpMaxDay = constrain(pumpMaxDay, (uint8_t)1, (uint8_t)12);
}
static void savePump() {
  if (!nvsLock()) return;
  prefs.begin("plantae_pump", false);
  prefs.putBool("en", pumpEnabled);
  prefs.putBool("al", pumpActiveLow);
  prefs.putUShort("run", pumpRunSec);
  prefs.putUShort("gap", pumpGapMin);
  prefs.putUChar("max", pumpMaxDay);
  prefs.end();
  nvsUnlock();
}
static void loadPump() {
  if (nvsLock()) {
    prefs.begin("plantae_pump", true);
    pumpEnabled   = prefs.getBool("en", false);
    pumpActiveLow = prefs.getBool("al", false);
    pumpRunSec    = prefs.getUShort("run", 5);
    pumpGapMin    = prefs.getUShort("gap", 60);
    pumpMaxDay    = prefs.getUChar("max", 4);
    prefs.end();
    nvsUnlock();
  }
  pumpClamp();
  pinMode(PUMP_GPIO, OUTPUT);
  pumpWrite(false);
  pumpLastRunMs = millis();
  pumpDayStartMs = millis();
}
static void pumpDayRoll() {
  if (millis() - pumpDayStartMs >= 86400000UL) { pumpDayStartMs = millis(); pumpDayCount = 0; }
}
static bool pumpStart(const char* why) {
  pumpDayRoll();
  if (pumpOn || pumpDayCount >= pumpMaxDay) return false;
  pumpWrite(true);
  pumpOnAtMs = millis();
  pumpLastRunMs = pumpOnAtMs;
  pumpEverRan = true;
  pumpDayCount++;
  strlcpy(pumpLastWhy, why, sizeof(pumpLastWhy));
  return true;
}
void pumpService() {
  const unsigned long now = millis();
  if (pumpOn) {
    if (now - pumpOnAtMs >= (unsigned long)pumpRunSec * 1000UL) pumpWrite(false);
    return;
  }
  if (!pumpEnabled) return;
  if (now - pumpLastCheckMs < 15000UL) return;
  pumpLastCheckMs = now;
  if (now - pumpLastRunMs < (unsigned long)pumpGapMin * 60000UL) return;
  const String st = plainStatusJson(0, plants[0].filteredZ);
  const bool thirsty = st.indexOf("\"key\":\"thirsty\"") >= 0 || st.indexOf("\"key\":\"drought\"") >= 0;
  if (!thirsty) return;
  const bool growerSaid = st.indexOf("\"soil_source\":\"grower\"") >= 0;
  if (pumpStart("plant thirsty") && growerSaid) soilAnswer = 0;
}
String pumpJson() {
  pumpDayRoll();
  String j = "{\"ok\":true,\"gpio\":" + String((int)PUMP_GPIO);
  j += ",\"enabled\":" + String(pumpEnabled ? "true" : "false");
  j += ",\"active_low\":" + String(pumpActiveLow ? "true" : "false");
  j += ",\"running\":" + String(pumpOn ? "true" : "false");
  j += ",\"run_sec\":" + String((int)pumpRunSec);
  j += ",\"gap_min\":" + String((int)pumpGapMin);
  j += ",\"max_day\":" + String((int)pumpMaxDay);
  j += ",\"runs_today\":" + String((int)pumpDayCount);
  j += ",\"last_run_min_ago\":" + (pumpEverRan ? String((millis() - pumpLastRunMs) / 60000UL) : String("null"));
  j += ",\"last_reason\":\"" + String(pumpLastWhy) + "\"}";
  return j;
}
// /pump                      report
// /pump?enable=0|1&secs=N&gap_min=N&max_day=N&active_low=0|1   settings
// /pump?test=1               one run now (counts toward the daily limit)
// /pump?stop=1               off now
void handlePump() {
  sendLocalApiHeaders();
  bool changed = false;
  if (server.hasArg("stop")) pumpWrite(false);
  if (server.hasArg("enable"))     { pumpEnabled = server.arg("enable").toInt() != 0; changed = true; }
  if (server.hasArg("secs"))       { pumpRunSec = (uint16_t)constrain(server.arg("secs").toInt(), 1L, 30L); changed = true; }
  if (server.hasArg("gap_min"))    { pumpGapMin = (uint16_t)constrain(server.arg("gap_min").toInt(), 10L, 1440L); changed = true; }
  if (server.hasArg("max_day"))    { pumpMaxDay = (uint8_t)constrain(server.arg("max_day").toInt(), 1L, 12L); changed = true; }
  if (server.hasArg("active_low")) {
    const bool al = server.arg("active_low").toInt() != 0;
    if (al != pumpActiveLow) { pumpActiveLow = al; pumpWrite(false); }
    changed = true;
  }
  if (changed) { pumpClamp(); savePump(); }
  if (server.hasArg("test") && !pumpStart("manual test")) {
    server.send(409, "application/json",
      "{\"ok\":false,\"error\":\"already running, or the daily limit of runs has been reached\"}");
    return;
  }
  server.send(200, "application/json", pumpJson());
}

// One plant, one word. Everything here is derived from measurements the
// device has actually taken; where it cannot tell, it says what it needs.
String plainStatusJson(uint8_t i, float zNow) {
  const char* key = "none";
  const char* word = "";
  String detail, action;
  float changePct = NAN;
  float refUsed = 0.0f;
  bool  corrected = false;

  const bool probe  = soilSensorPresent && currentSoilPercent >= 0;
  const bool wet    = probe ? (currentSoilPercent >= 55) : (soilAnswerFresh() && soilAnswer == 2);
  const bool dry    = probe ? (currentSoilPercent < 35)  : (soilAnswerFresh() && soilAnswer == 1);
  const char* soil  = wet ? "wet" : (dry ? "dry" : "unknown");

  if (i >= MAX_PLANTS) {
    key = "none";
  } else if (zNow == -2.0f) {
    key = "not_calibrated"; word = "Not calibrated";
    detail = "The device has no calibration to turn its signal into a reading.";
    action = "Capture the reference resistors on the Calibrate page.";
  } else if (zNow == -3.0f || zNow == -4.0f) {
    key = "out_of_range"; word = "Out of range";
    detail = "The plant reads outside the range the device was calibrated for.";
    action = "Move the clips closer together, or capture a larger reference resistor.";
  } else if (!(zNow > 0.0f) || plantDx[i] == DX_CONTACT_FAULT) {
    key = "check_clips"; word = "Check the clips";
    detail = "The device is not getting a steady signal through the plant.";
    action = "Re-seat both clips on the leaf and make sure they do not touch each other.";
  } else if (statusSmoothN[i] < STATUS_MIN_READINGS) {
    key = "settling"; word = "Settling";
    detail = "Collecting readings: " + String((unsigned long)statusSmoothN[i]) + " of " + String((int)STATUS_MIN_READINGS) + ".";
    action = "Leave the clips where they are.";
  } else {
    // Like with like: corrected against corrected when both exist.
    float now = 0.0f;
    if (statusRefComp[i] > 0.0f && statusCompN[i] >= STATUS_MIN_READINGS) {
      now = statusSmoothComp[i]; refUsed = statusRefComp[i]; corrected = true;
    } else if (statusRefRaw[i] > 0.0f) {
      now = statusSmoothRaw[i]; refUsed = statusRefRaw[i];
    }
    if (!(refUsed > 0.0f)) {
      key = "no_reference"; word = "Needs a starting point";
      detail = "The device judges this plant against itself, and has not been told what healthy looks like yet.";
      action = "Water the plant, wait an hour, then press \"This plant is healthy now\".";
    } else {
      changePct = (now - refUsed) / refUsed * 100.0f;
      const String pc = String(fabsf(changePct), 0) + " %";
      if (plantDx[i] == DX_MEMBRANE_LOSS || plantDx[i] == DX_MACERATION) {
        key = "tissue_damage"; word = "Possible tissue damage";
        detail = "The way the signal changes with frequency no longer looks like healthy cells.";
        action = "Inspect this plant closely for rot, cold injury or disease.";
      } else if (changePct >= STATUS_THIRSTY_PCT) {
        const bool severe = changePct >= STATUS_DROUGHT_PCT;
        if (wet) {
          key = "overwatered"; word = "Overwatered";
          detail = "Resistance is " + pc + " above this plant's healthy level while the soil is wet. Water is there but the plant is not taking it up.";
          action = "Stop watering and let the soil dry. Check the roots for rot if it does not recover.";
        } else if (dry) {
          key = severe ? "drought" : "thirsty";
          word = severe ? "Drought stress" : "Thirsty";
          detail = "Resistance is " + pc + " above this plant's healthy level and the soil is dry. There is less free water in the tissue.";
          action = severe ? "Water now. This plant has been short of water for some time."
                          : "Water this plant soon.";
        } else {
          key = "water_stress"; word = "Water stress";
          detail = "Resistance is " + pc + " above this plant's healthy level. That means less free water in the tissue, but the reading alone cannot say why.";
          action = "Feel the soil and tell the device: dry means thirsty, wet means overwatered.";
        }
      } else if (changePct <= STATUS_WET_PCT) {
        key = "well_watered"; word = "Well watered";
        detail = "Resistance is " + pc + " below this plant's healthy level, as it is after watering.";
        action = wet ? "No water needed. If the soil stays wet for days, hold off watering."
                     : "No water needed.";
      } else if (plantDx[i] == DX_RECOVERY_LOSS) {
        key = "not_recovering"; word = "Not recovering at night";
        detail = "The daytime reading looks normal, but the plant is no longer getting back to its night-time level.";
        action = "Check watering and roots over the next few days.";
      } else {
        key = "healthy"; word = "Healthy";
        detail = "Within " + String((int)STATUS_THIRSTY_PCT) + " % of this plant's healthy level.";
        action = "Nothing to do.";
      }
    }
  }

  String j = "{\"key\":\""; j += key; j += "\"";
  j += ",\"word\":\"" + jsonEscape(String(word)) + "\"";
  j += ",\"auto_water\":" + String(pumpEnabled ? "true" : "false");
  j += ",\"waterings_today\":" + String((int)pumpDayCount);
  j += ",\"detail\":\"" + jsonEscape(detail) + "\"";
  j += ",\"action\":\"" + jsonEscape(action) + "\"";
  j += ",\"change_pct\":" + (isfinite(changePct) ? String(changePct, 1) : String("null"));
  j += ",\"reference_ohm\":" + (refUsed > 0.0f ? String(refUsed, 0) : String("null"));
  j += ",\"temperature_corrected\":" + String(corrected ? "true" : "false");
  j += ",\"soil\":\""; j += soil; j += "\"";
  j += ",\"soil_source\":\""; j += (probe ? "probe" : (soilAnswerFresh() ? "grower" : "none")); j += "\"";
  j += ",\"readings\":" + String((unsigned long)(i < MAX_PLANTS ? statusSmoothN[i] : 0));
  j += ",\"provisional\":true}";
  return j;
}

// /plant_ref?set=1[&node=N]   take the present level as "healthy"
// /plant_ref?clear=1[&node=N] forget it
void handlePlantRef() {
  sendLocalApiHeaders();
  int node = server.hasArg("node") ? server.arg("node").toInt() : 0;
  if (node < 0 || node >= MAX_PLANTS) node = 0;
  if (server.hasArg("clear")) {
    statusRefRaw[node] = 0.0f; statusRefComp[node] = 0.0f;
    saveStatusRef();
    server.send(200, "application/json", "{\"ok\":true,\"cleared\":true}");
    return;
  }
  if (!server.hasArg("set")) {
    String j = "{\"ok\":true,\"reference_ohm\":" + String(statusRefRaw[node], 0);
    j += ",\"reference_comp_ohm\":" + String(statusRefComp[node], 0) + "}";
    server.send(200, "application/json", j);
    return;
  }
  if (statusSmoothN[node] < STATUS_MIN_READINGS || !(statusSmoothRaw[node] > 0.0f)) {
    server.send(409, "application/json",
      "{\"ok\":false,\"error\":\"not enough steady readings yet, leave the clips on for a minute and try again\"}");
    return;
  }
  statusRefRaw[node]  = statusSmoothRaw[node];
  statusRefComp[node] = (statusCompN[node] >= STATUS_MIN_READINGS) ? statusSmoothComp[node] : 0.0f;
  saveStatusRef();
  String j = "{\"ok\":true,\"reference_ohm\":" + String(statusRefRaw[node], 0);
  j += ",\"reference_comp_ohm\":" + String(statusRefComp[node], 0) + "}";
  server.send(200, "application/json", j);
}

// /soil_check?state=dry|wet|clear   what the grower felt in the pot
void handleSoilCheck() {
  sendLocalApiHeaders();
  String st = server.hasArg("state") ? server.arg("state") : "";
  st.toLowerCase();
  if (st == "dry")      { soilAnswer = 1; soilAnswerAtMs = millis(); }
  else if (st == "wet") { soilAnswer = 2; soilAnswerAtMs = millis(); }
  else if (st == "clear") { soilAnswer = 0; }
  else {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"state must be dry, wet or clear\"}");
    return;
  }
  server.send(200, "application/json", "{\"ok\":true}");
}

static float precisionModelPredictR(uint8_t plantIdx, float vppMv) {
  if (plantIdx >= MAX_PLANTS) return -1.0f;
  if (!isfinite(vppMv) || vppMv <= 0.0f) return -1.0f;

  const float A = precisionModelA[plantIdx];
  const float B = precisionModelB[plantIdx];
  float r = -1.0f;

  switch (precisionModelKind[plantIdx]) {
    case PMODEL_DIVIDER: {              // V = A*R/(B+R)  ->  R = B*V/(A-V)
      if (!(A > vppMv)) return -1.0f;   // at/above asymptote
      r = B * vppMv / (A - vppMv);
      break;
    }
    case PMODEL_SERIES: {               // V = A/(R+B)    ->  R = A/V - B
      r = (A / vppMv) - B;
      break;
    }
    case PMODEL_POWER: {                // V = A*R^B      ->  R = (V/A)^(1/B)
      if (!(A > 0.0f) || fabsf(B) < 1e-6f) return -1.0f;
      r = powf(vppMv / A, 1.0f / B);
      break;
    }
    case PMODEL_LINEAR: {               // V = A*R + B    ->  R = (V - B)/A
      if (!(A > 0.0f)) return -1.0f;    // a current source has positive slope
      r = (vppMv - B) / A;
      break;
    }
    default: return -1.0f;
  }

  if (!isfinite(r) || r <= 0.0f) return -1.0f;
  return r;
}

// Fit the three candidate shapes to an arbitrary subset of calibration points.
// Returns how many candidates were successfully fitted (0..3).
static int precisionFitCandidates(uint8_t plantIdx, const int* pts, int n,
                                  uint8_t* kinds, float* As, float* Bs) {
  if (n < 2) return 0;   // callers must supply arrays of >= 4 (now 4 shapes)

  float xs[PRECISION_POINTS], ys[PRECISION_POINTS], ws[PRECISION_POINTS];
  float a, b;
  int found = 0;

  // 1/V is shared by the divider and series linearisations.
  for (int i = 0; i < n; ++i) {
    ys[i] = 1.0f / precisionVppMv[plantIdx][pts[i]];
    ws[i] = 1.0f / (ys[i] * ys[i]);          // -> relative-error objective
  }

  // --- divider: 1/V = (Rs/K)*(1/R) + 1/K ---
  for (int i = 0; i < n; ++i) xs[i] = 1.0f / precisionOhms[pts[i]];
  if (precisionFitLinear(xs, ys, ws, n, a, b) && b > 0.0f && a > 0.0f) {
    const float K = 1.0f / b;
    const float Rs = a * K;
    if (isfinite(K) && isfinite(Rs) && K > 0.0f && Rs > 0.0f) {
      kinds[found] = PMODEL_DIVIDER; As[found] = K; Bs[found] = Rs; found++;
    }
  }

  // --- series: 1/V = (1/K)*R + Rs/K ---
  for (int i = 0; i < n; ++i) xs[i] = precisionOhms[pts[i]];
  if (precisionFitLinear(xs, ys, ws, n, a, b) && a > 0.0f) {
    const float K = 1.0f / a;
    const float Rs = b * K;
    if (isfinite(K) && isfinite(Rs) && K > 0.0f) {
      kinds[found] = PMODEL_SERIES; As[found] = K; Bs[found] = Rs; found++;
    }
  }

  // --- power law: log10(V) = p*log10(R) + log10(A). Already balanced by the
  //     log transform, so it needs no extra weighting. ---
  for (int i = 0; i < n; ++i) {
    xs[i] = log10f(precisionOhms[pts[i]]);
    ys[i] = log10f(precisionVppMv[plantIdx][pts[i]]);
  }
  if (precisionFitLinear(xs, ys, nullptr, n, a, b) && fabsf(a) > 1e-6f) {
    const float A2 = powf(10.0f, b);
    if (isfinite(A2) && A2 > 0.0f) {
      kinds[found] = PMODEL_POWER; As[found] = A2; Bs[found] = a; found++;
    }
  }

  // --- linear (current source): V = A*R + B, no transform needed ---
  // Weight 1/V^2 so this minimises RELATIVE error, matching the objective the
  // other three are fitted under. Without it the fit would chase the largest
  // voltages and the low-resistance points would carry no weight at all.
  for (int i = 0; i < n; ++i) {
    xs[i] = precisionOhms[pts[i]];
    ys[i] = precisionVppMv[plantIdx][pts[i]];
    ws[i] = 1.0f / (ys[i] * ys[i]);
  }
  if (precisionFitLinear(xs, ys, ws, n, a, b) && a > 0.0f) {
    if (isfinite(a) && isfinite(b)) {
      kinds[found] = PMODEL_LINEAR; As[found] = a; Bs[found] = b; found++;
    }
  }

  return found;
}


// Log-linear interpolation across a subset -- i.e. the ORIGINAL resolver,
// evaluated here so it can compete fairly against the fitted models.
static float precisionInterpOnSubset(uint8_t plantIdx, const int* pts, int n,
                                     float vppMv) {
  if (n < 2) return -1.0f;

  int order[PRECISION_POINTS];
  for (int i = 0; i < n; ++i) order[i] = pts[i];
  for (int i = 1; i < n; ++i) {                    // insertion sort by Vpp
    const int key = order[i];
    const float kv = precisionVppMv[plantIdx][key];
    int j = i - 1;
    while (j >= 0 && precisionVppMv[plantIdx][order[j]] > kv) {
      order[j + 1] = order[j]; --j;
    }
    order[j + 1] = key;
  }

  const float lo = precisionVppMv[plantIdx][order[0]];
  const float hi = precisionVppMv[plantIdx][order[n - 1]];
  if (vppMv < lo || vppMv > hi) return -1.0f;

  for (int k = 0; k < n - 1; ++k) {
    const float v0 = precisionVppMv[plantIdx][order[k]];
    const float v1 = precisionVppMv[plantIdx][order[k + 1]];
    if (v0 <= vppMv && vppMv <= v1) {
      if (fabsf(v1 - v0) < PRECISION_MIN_ANCHOR_GAP_MV) return -1.0f;
      const float f = constrain((vppMv - v0) / (v1 - v0), 0.0f, 1.0f);
      const float r = powf(10.0f,
        log10f(precisionOhms[order[k]]) +
        f * (log10f(precisionOhms[order[k + 1]]) - log10f(precisionOhms[order[k]])));
      return (isfinite(r) && r > 0.0f) ? r : -1.0f;
    }
  }
  return -1.0f;
}

// Choose the resolver by LEAVE-ONE-OUT CROSS-VALIDATION.
//
// Each calibration point is held out in turn, every method is rebuilt from the
// remaining points, and asked to predict the held-out resistor. The error is
// RMS of |log10(Rpredicted/Rtrue)| expressed as a percentage.
//
// This is the honest question -- "how well does this method predict a
// resistance it was NOT calibrated at?" -- and it is exactly the situation a
// plant presents. It also settles the sparse-vs-dense tradeoff automatically:
// with few reference points the fitted model wins by a wide margin, while with
// a dense set plain interpolation can be competitive, and the firmware simply
// picks whichever actually measured better on this node's own data.
void precisionFitModel(uint8_t plantIdx) {
  if (plantIdx >= MAX_PLANTS) return;

  precisionModelKind[plantIdx]   = PMODEL_NONE;
  precisionModelA[plantIdx]      = 0.0f;
  precisionModelB[plantIdx]      = 0.0f;
  precisionModelRmsPct[plantIdx] = NAN;
  precisionModelPoints[plantIdx] = 0;

  int pts[PRECISION_POINTS];
  int n = 0;
  for (uint8_t i = 0; i < PRECISION_POINTS; ++i) {
    if (!precisionPointUsable[plantIdx][i]) continue;
    if (precisionVppMv[plantIdx][i] >= PRECISION_MIN_VPP_MV && precisionOhms[i] > 0.0f)
      pts[n++] = i;
  }
  precisionModelPoints[plantIdx] = (uint8_t)n;
  if (n < PRECISION_MODEL_MIN_POINTS) return;

  // Accumulators indexed by PrecisionModelKind, plus one slot for interp.
  float sq[PMODEL_KIND_COUNT]  = {0, 0, 0, 0, 0};
  int   cnt[PMODEL_KIND_COUNT] = {0, 0, 0, 0, 0};
  float interpSq = 0.0f;
  int   interpCnt = 0;

  int sub[PRECISION_POINTS];
  uint8_t kinds[PMODEL_KIND_COUNT];
  float As[PMODEL_KIND_COUNT], Bs[PMODEL_KIND_COUNT];

  for (int held = 0; held < n; ++held) {
    int m = 0;
    for (int i = 0; i < n; ++i) if (i != held) sub[m++] = pts[i];
    if (m < 2) continue;

    const float vHeld = precisionVppMv[plantIdx][pts[held]];
    const float rHeld = precisionOhms[pts[held]];

    const float ip = precisionInterpOnSubset(plantIdx, sub, m, vHeld);
    if (ip > 0.0f) {
      const float d = log10f(ip / rHeld);
      interpSq += d * d; interpCnt++;
    }

    const int found = precisionFitCandidates(plantIdx, sub, m, kinds, As, Bs);
    for (int c = 0; c < found; ++c) {
      const float p = precisionPredictWith(kinds[c], As[c], Bs[c], vHeld);
      if (p > 0.0f) {
        const float d = log10f(p / rHeld);
        sq[kinds[c]] += d * d;
        cnt[kinds[c]]++;
      }
    }
  }

  // A method must have predicted nearly every held-out point to be eligible;
  // one that only works on part of the range is not usable as a resolver.
  const int need = (n > 1) ? (n - 1) : 1;

  float bestCv = INFINITY;
  uint8_t bestKind = PMODEL_NONE;
  for (uint8_t k = PMODEL_DIVIDER; k <= PMODEL_LINEAR; ++k) {
    if (cnt[k] < need) continue;
    const float cv = (powf(10.0f, sqrtf(sq[k] / (float)cnt[k])) - 1.0f) * 100.0f;
    if (isfinite(cv) && cv < bestCv) { bestCv = cv; bestKind = k; }
  }

  const float interpCv = (interpCnt >= need)
    ? (powf(10.0f, sqrtf(interpSq / (float)interpCnt)) - 1.0f) * 100.0f
    : INFINITY;

  // Interpolation wins ties and wins outright when it generalises better; it
  // has the useful property of passing exactly through every captured anchor.
  if (bestKind == PMODEL_NONE || !(bestCv < interpCv) ||
      bestCv > PRECISION_MODEL_MAX_RMS_PCT) {
    precisionModelRmsPct[plantIdx] = isfinite(interpCv) ? interpCv : NAN;
    return;   // kind stays PMODEL_NONE -> resolver falls back to interpolation
  }

  // Refit the winning shape on the FULL set for the parameters actually used.
  const int found = precisionFitCandidates(plantIdx, pts, n, kinds, As, Bs);
  for (int c = 0; c < found; ++c) {
    if (kinds[c] == bestKind) {
      precisionModelKind[plantIdx]   = bestKind;
      precisionModelA[plantIdx]      = As[c];
      precisionModelB[plantIdx]      = Bs[c];
      precisionModelRmsPct[plantIdx] = bestCv;
      return;
    }
  }
  precisionModelRmsPct[plantIdx] = isfinite(interpCv) ? interpCv : NAN;
}

// True when the fitted model beat interpolation under cross-validation.
static bool precisionModelUsable(uint8_t plantIdx) {
  return plantIdx < MAX_PLANTS &&
         precisionModelKind[plantIdx] != PMODEL_NONE &&
         isfinite(precisionModelRmsPct[plantIdx]) &&
         precisionModelRmsPct[plantIdx] <= PRECISION_MODEL_MAX_RMS_PCT;
}

float resistanceFromPrecisionVpp(uint8_t plantIdx, float vppMv) {
  if (plantIdx >= MAX_PLANTS || !isfinite(vppMv) || vppMv < PRECISION_MIN_VPP_MV)
    return -1.0f;

  precisionLastMatchedOhms[plantIdx] = 0.0f;
  precisionLastMatchErrorPct[plantIdx] = NAN;
  // Default to "refused"; the success paths below upgrade this.
  precisionResolveMethod[plantIdx] = "reject";

  precisionUpdateCalibrationCount(plantIdx);

  // The live table is empty but the fixture has been characterised.
  //
  // `fix <ohms>` fills the fixture table: the same instrument, the same known
  // resistors, captured at every sweep frequency including the one the live
  // measurement runs at. On 15 Nov 2026 the board was calibrated that way at
  // 10 k / 33 k / 68 k / 100 k and checked against a 47 k it had never seen
  // (46.49 k) -- and the live reading still refused everything, because this
  // function only ever looked at the other table, which nobody had filled.
  // The sweep and the live reading are the same measurement at this
  // frequency, so the fixture's interpolation is used here too. Outside its
  // span the reading is still refused, exactly as before.
  if (precisionCalibrationCount[plantIdx] == 0 && fixtureSolved[plantIdx]) {
    const int fi = fixtureLiveFreqIndex();
    if (fi >= 0) {
      const float zf = fixtureZ(plantIdx, (uint8_t)fi, vppMv);
      if (zf > 0.0f) {
        precisionResolveMethod[plantIdx] = "interp";
        return zf;
      }
      return -3.0f;
    }
  }

  int captured[PRECISION_POINTS];
  int count = 0;
  if (!precisionBuildInverseOrder(plantIdx, captured, count)) {
    // One or more near-duplicate VPP anchors can still identify a resistor if
    // the current reading is an exact anchor; test that before rejecting the
    // inverse map as ambiguous.
    float errPct = NAN;
    const int best = precisionFindBestAnchor(plantIdx, vppMv, &errPct);
    if (best >= 0) {
      precisionLastMatchedOhms[plantIdx] = precisionOhms[best];
      precisionLastMatchErrorPct[plantIdx] = errPct;
      precisionResolveMethod[plantIdx] = "anchor";
      return precisionOhms[best];
    }
    return (best == -2) ? -4.0f : -3.0f;
  }

  if (count < PRECISION_MIN_CAL_POINTS) {
    float errPct = NAN;
    const int best = precisionFindBestAnchor(plantIdx, vppMv, &errPct);
    if (best >= 0) {
      precisionLastMatchedOhms[plantIdx] = precisionOhms[best];
      precisionLastMatchErrorPct[plantIdx] = errPct;
      precisionResolveMethod[plantIdx] = "anchor";
      return precisionOhms[best];
    }
    return -2.0f;
  }

  // The fitted transfer function, used both as an answer in its own right and
  // as a sanity check on anchor snapping below.
  const float modelR = precisionModelUsable(plantIdx)
    ? precisionModelPredictR(plantIdx, vppMv)
    : -1.0f;

  // Exact reference lock ALWAYS wins before any interpolation-envelope logic.
  // This is what makes a physically connected 10 kΩ reference read as exactly
  // 10,000 Ω even when the measured transfer curve is not globally monotonic.
  //
  // The snap is now cross-checked against the model: a Vpp can drift into
  // another anchor's tolerance window, and snapping on voltage proximity alone
  // would then report a confidently wrong decade. If the model disagrees with
  // the candidate anchor by more than PRECISION_ANCHOR_MODEL_AGREE in log10
  // space, the snap is refused and the model's own answer is used instead.
  float matchErrorPct = NAN;
  // Only the main lock is gated. The two fallbacks further up fire when the
  // inverse map is ambiguous or has too few points; disabling those would make
  // the device refuse rather than answer, losing a safety net without gaining
  // any honesty.
  const int exactAnchor = cfgAnchorSnap
    ? precisionFindBestAnchor(plantIdx, vppMv, &matchErrorPct)
    : -1;
  if (exactAnchor >= 0) {
    bool agrees = true;
    if (modelR > 0.0f && precisionOhms[exactAnchor] > 0.0f) {
      agrees = fabsf(log10f(modelR / precisionOhms[exactAnchor]))
                 <= PRECISION_ANCHOR_MODEL_AGREE;
    }
    if (agrees) {
      precisionLastMatchedOhms[plantIdx] = precisionOhms[exactAnchor];
      precisionLastMatchErrorPct[plantIdx] = matchErrorPct;
      precisionResolveMethod[plantIdx] = "anchor";
      return precisionOhms[exactAnchor];
    }
  } else if (exactAnchor == -2 && modelR <= 0.0f) {
    // Ambiguous anchors and no model to break the tie.
    return -4.0f;
  }

  // No exact reference. Use the fitted physical curve rather than interpolating
  // log-linearly between neighbours, which assumes a relationship the front end
  // does not actually have and is the main source of error between anchors.
  if (modelR > 0.0f) {
    precisionResolveMethod[plantIdx] = "model";
    return modelR;
  }

  const float minV = precisionVppMv[plantIdx][captured[0]];
  const float maxV = precisionVppMv[plantIdx][captured[count - 1]];
  if (vppMv < minV || vppMv > maxV) return -3.0f;

  int lo = -1;
  int hi = -1;
  for (int k = 0; k < count - 1; ++k) {
    const float v0 = precisionVppMv[plantIdx][captured[k]];
    const float v1 = precisionVppMv[plantIdx][captured[k + 1]];
    if (v0 <= vppMv && vppMv <= v1) {
      lo = captured[k];
      hi = captured[k + 1];
      break;
    }
  }

  if (lo < 0 || hi < 0) return -3.0f;

  const float v0 = precisionVppMv[plantIdx][lo];
  const float v1 = precisionVppMv[plantIdx][hi];
  if (!isfinite(v0) || !isfinite(v1) || fabsf(v1 - v0) < PRECISION_MIN_ANCHOR_GAP_MV)
    return -4.0f;

  float fraction = (vppMv - v0) / (v1 - v0);
  fraction = constrain(fraction, 0.0f, 1.0f);

  const float logR0 = log10f(precisionOhms[lo]);
  const float logR1 = log10f(precisionOhms[hi]);
  const float result = powf(10.0f, logR0 + fraction * (logR1 - logR0));

  if (!isfinite(result) || result <= 0.0f) return -4.0f;
  precisionResolveMethod[plantIdx] = "interp";
  return result;
}

static void precisionComputeSigma(uint8_t plantIdx, float vppMv,
                                  float noiseMv, float resolvedOhms) {
  if (plantIdx >= MAX_PLANTS) return;

  precisionSigmaOhm[plantIdx] = NAN;
  precisionSigmaPct[plantIdx] = NAN;
  precisionSnrDb[plantIdx]    = NAN;

  if (!isfinite(resolvedOhms) || resolvedOhms <= 0.0f) return;
  if (!isfinite(vppMv) || vppMv <= 0.0f) return;

  // Signal-to-noise of the raw waveform, in dB.
  if (isfinite(noiseMv) && noiseMv > 0.0f) {
    precisionSnrDb[plantIdx] = 20.0f * log10f(vppMv / noiseMv);
  }

  // Standard error of the reported Vpp. Each measurement is the median of
  // PRECISION_REPEATS independent bursts, so the noise on the median falls
  // roughly as 1/sqrt(n).
  const float sigmaV = (isfinite(noiseMv) && noiseMv > 0.0f)
    ? noiseMv / sqrtf((float)PRECISION_REPEATS)
    : 0.0f;

  if (sigmaV <= 0.0f) return;

  // An exact reference lock is bounded by the anchor acceptance window, not by
  // the interpolation slope.
  if (precisionResolveMethod[plantIdx] &&
      strcmp(precisionResolveMethod[plantIdx], "anchor") == 0) {
    const float tol = precisionAnchorTolerance(vppMv);
    const float rel = (vppMv > 0.0f) ? (tol / vppMv) : 0.0f;
    precisionSigmaPct[plantIdx] = constrain(rel * 100.0f, 0.0f, 100.0f);
    precisionSigmaOhm[plantIdx] = resolvedOhms * rel;
    return;
  }

  // A model-resolved reading has an analytic slope, so use it. Falling through
  // to the interpolation branch below meant any reading OUTSIDE the captured
  // anchor range -- exactly the range the fitted model exists to cover --
  // reported no uncertainty at all, and the dashboard showed a bare number
  // with nothing to say how far it could be off.
  if (precisionResolveMethod[plantIdx] &&
      strcmp(precisionResolveMethod[plantIdx], "model") == 0) {
    const float A = precisionModelA[plantIdx];
    const float B = precisionModelB[plantIdx];
    // The four slopes are in plantae_math.h so tests/test_math.cpp can
    // pin them. The LINEAR case being a constant 1/A -- rather than the
    // divider's runaway A*B/(A-V)^2 -- is the whole case for the current
    // source, so it is worth having a test that fails if it ever changes.
    const float dRdV = precisionDRdVWith(precisionModelKind[plantIdx],
                                         A, B, vppMv, resolvedOhms);
    if (isfinite(dRdV)) {
      const float sOhm = fabsf(dRdV) * sigmaV;
      precisionSigmaOhm[plantIdx] = sOhm;
      precisionSigmaPct[plantIdx] = constrain((sOhm / resolvedOhms) * 100.0f, 0.0f, 100.0f);
    }
    return;
  }

  // Otherwise re-derive the bracketing anchors and use the local slope.
  int captured[PRECISION_POINTS];
  int count = 0;
  if (!precisionBuildInverseOrder(plantIdx, captured, count) || count < 2) return;

  int lo = -1, hi = -1;
  for (int k = 0; k < count - 1; ++k) {
    const float v0 = precisionVppMv[plantIdx][captured[k]];
    const float v1 = precisionVppMv[plantIdx][captured[k + 1]];
    if (v0 <= vppMv && vppMv <= v1) { lo = captured[k]; hi = captured[k + 1]; break; }
  }
  if (lo < 0 || hi < 0) return;

  const float v0 = precisionVppMv[plantIdx][lo];
  const float v1 = precisionVppMv[plantIdx][hi];
  const float dv = v1 - v0;
  if (!isfinite(dv) || fabsf(dv) < PRECISION_MIN_ANCHOR_GAP_MV) return;

  const float dLogR = log10f(precisionOhms[hi]) - log10f(precisionOhms[lo]);
  const float slope = dLogR / dv;                       // d(log10 R)/dV

  const float sigmaR = resolvedOhms * logf(10.0f) * fabsf(slope) * sigmaV;
  if (!isfinite(sigmaR) || sigmaR < 0.0f) return;

  precisionSigmaOhm[plantIdx] = sigmaR;
  precisionSigmaPct[plantIdx] =
    constrain((sigmaR / resolvedOhms) * 100.0f, 0.0f, 1000.0f);
}

float formatResistanceForLog(float ohms) {
  return ohms;
}









// ISO-8601 UTC timestamp from the ESP32 clock.
// Returns an empty string if time is not synchronized.
String isoNowUtc() {
  time_t now = time(nullptr);
  if (now <= 1700000000) return "";
  struct tm tmUtc;
  gmtime_r(&now, &tmUtc);
  char buf[32];
  strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tmUtc);
  return String(buf);
}

String isoUtcFromEpoch(time_t epoch) {
  if (epoch <= 1700000000) return "";
  struct tm tmUtc;
  gmtime_r(&epoch, &tmUtc);
  char buf[32];
  strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tmUtc);
  return String(buf);
}

// -------------------------------------------------------------
// HTTPS Telemetry to Supabase
// -------------------------------------------------------------
void addSupabaseAuthHeaders(HTTPClient& https) {
  // Both legacy JWT anon keys and newer sb_publishable_* keys are supplied
  // through the apikey header. Only a JWT-style anon key is repeated as a
  // Bearer token; a publishable key is not a JWT and must not be used that way.
  https.addHeader("apikey", supabaseApiKey);
  String key = String(supabaseApiKey);
  if (key.startsWith("eyJ")) {
    https.addHeader("Authorization", String("Bearer ") + key);
  }
}

// ═══════════════════════════════════════════════════════════════════
// STORE-AND-FORWARD TELEMETRY JOURNAL
//
// Plantae is a FIELD instrument. It is expected to run for days or weeks
// somewhere with no signal, and to hand over everything it recorded the next
// time it sees a network.
//
// The previous behaviour was the opposite of that: pushTelemetryToSupabase()
// returned immediately when Wi-Fi was down and the reading was simply
// discarded. Every measurement taken away from a network was lost.
//
// This journal is an append-only binary log on LittleFS with a "sent"
// watermark held in NVS. Readings accumulate offline; when a network appears
// the backlog is uploaded oldest-first in batches, and the watermark only
// advances after the server confirms the write. A failed or interrupted upload
// therefore re-sends rather than loses.
//
// Records are fixed-size and CRC-checked so a power cut mid-write costs at
// most the one truncated record, not the file.
// ═══════════════════════════════════════════════════════════════════

#define JOURNAL_PATH        "/telemetry.jrn"
#define JOURNAL_REC_BYTES   28
#define JOURNAL_BATCH       32          // rows per upload call (RPC caps at 64)
// Leave headroom below the partition size so a full journal can never wedge
// the filesystem and block the config files.
// Journal size ceiling.
//
// This was a fixed 1400 kB. The min_spiffs partition table gives LittleFS
// 0x20000 = 128 kB, so the cap was ELEVEN TIMES the whole filesystem and
// therefore never reached: journalAppend() always believed it had room, the
// write failed with "No more free space", and journalDropped was only
// incremented in the branch that could never run. Readings were being lost
// silently while the serial log filled with lfs errors. Now derived from the
// filesystem itself at boot, with headroom left for the CSV log and LittleFS
// metadata.
uint32_t journalSoftCap = 64UL * 1024UL;
#define CSV_LOG_MAX_BYTES   ((uint32_t)(24UL * 1024UL))

struct __attribute__((packed)) JournalRec {
  uint32_t uptimeMs;    // millis() at capture
  uint32_t epoch;       // UTC seconds, or 0 if the clock was not yet set
  float    z;           // resolved ohms (negative values are sentinels)
  float    vpp;         // raw mV
  float    sigmaPct;    // 1-sigma uncertainty, %
  uint8_t  node;
  uint8_t  soil;        // 0..100
  uint8_t  quality;     // 0..100
  uint8_t  gain;        // PGA index
  uint8_t  method;      // 0 reject | 1 anchor | 2 interp | 3 model
  uint8_t  flags;       // bit0 = ADC saturated
  uint16_t crc;
};

uint32_t journalSentOffset = 0;         // bytes already confirmed uploaded
uint32_t journalDropped = 0;            // records lost to a full filesystem
SemaphoreHandle_t journalMutex = nullptr;

static uint16_t crc16(const uint8_t* d, size_t n) {
  uint16_t c = 0xFFFF;
  for (size_t i = 0; i < n; ++i) {
    c ^= (uint16_t)d[i] << 8;
    for (uint8_t b = 0; b < 8; ++b)
      c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021) : (uint16_t)(c << 1);
  }
  return c;
}

static uint8_t methodCode(const char* m) {
  if (!m) return 0;
  if (!strcmp(m, "anchor")) return 1;
  if (!strcmp(m, "interp")) return 2;
  if (!strcmp(m, "model"))  return 3;
  return 0;
}
static const char* methodName(uint8_t c) {
  switch (c) { case 1: return "anchor"; case 2: return "interp"; case 3: return "model"; }
  return "reject";
}

void journalLoadState() {
  if (nvsLock()) {
    prefs.begin("plantae_jrn", true);
    journalSentOffset = prefs.getULong("sent", 0);
    journalDropped    = prefs.getULong("dropped", 0);
    prefs.end();
    nvsUnlock();
  }
  // A watermark beyond the current file means the journal was rotated or
  // cleared out from under us; restart from the beginning rather than
  // silently skipping everything.
  File f = LittleFS.open(JOURNAL_PATH, "r");
  const uint32_t sz = f ? (uint32_t)f.size() : 0;
  if (f) f.close();
  if (journalSentOffset > sz) journalSentOffset = 0;
}

static void journalSaveOffset() {
  if (!nvsLock(200)) return;
  prefs.begin("plantae_jrn", false);
  prefs.putULong("sent", journalSentOffset);
  prefs.putULong("dropped", journalDropped);
  prefs.end();
  nvsUnlock();
}

uint32_t journalSize() {
  File f = LittleFS.open(JOURNAL_PATH, "r");
  if (!f) return 0;
  const uint32_t s = (uint32_t)f.size();
  f.close();
  return s;
}

uint32_t journalPendingRecords() {
  const uint32_t sz = journalSize();
  return (sz > journalSentOffset) ? (sz - journalSentOffset) / JOURNAL_REC_BYTES : 0;
}

// Drop the fully-uploaded prefix once everything has been confirmed. Done only
// when the backlog is empty so an upload can never race a rotation.
static void journalRotateIfDrained() {
  const uint32_t sz = journalSize();
  if (sz == 0 || journalSentOffset < sz) return;
  if (sz < 64UL * 1024UL) return;            // not worth the rewrite yet
  LittleFS.remove(JOURNAL_PATH);
  journalSentOffset = 0;
  journalSaveOffset();
}

// Is the live path actually delivering right now?
//
// Not "is Wi-Fi up" -- that was the assumption that produced the duplicates.
// A confirmed 2xx from push_device_telemetry within the grace window is the
// only evidence that a reading taken now will reach the cloud without the
// journal's help.
static inline bool cloudLiveDelivering() {
  if (!cloudSync || WiFi.status() != WL_CONNECTED || !supabaseConfigured()) return false;
  if (lastPushOkMs == 0) return false;
  return (millis() - lastPushOkMs) < CLOUD_LIVE_GRACE_MS;
}

bool journalAppend(uint8_t nodeIdx) {
  if (nodeIdx >= MAX_PLANTS) return false;

  // The journal exists so nothing is lost when there is NO network. While the
  // live push is confirmed to be delivering, journalling this reading only
  // creates a second copy of a row the cloud already has -- which is exactly
  // what the 19 % duplication was.
  //
  // The residual gap is bounded and worth stating: if the link dies in the
  // window between a confirmed push and the grace expiring, up to
  // CLOUD_LIVE_GRACE_MS of readings are neither pushed nor journalled. The
  // local CSV log still has them; they simply do not reach Supabase. Making
  // that window zero would mean journalling everything and de-duplicating at
  // the server, which the fixed-size record cannot support.
  //
  // The sequence test that used to be here was wrong, and measurably so: the
  // ratio only moved 1.19 -> 1.15. The journal ticks every 10 s while the push
  // runs every 2 s, so by the time the journal fires a NEWER measurement has
  // almost always arrived -- the sequences differ, the guard passes, the row
  // is journalled, and the next push sends that same measurement anyway. It
  // only ever caught the minority case where nothing had been measured in
  // between.
  //
  // The rule is simply: while the live path is confirmed to be delivering,
  // the journal records nothing. It exists for the no-network case.
  if (cloudLiveDelivering()) return false;

  JournalRec r = {};
  r.uptimeMs = millis();
  r.epoch    = networkTimeValid ? (uint32_t)time(nullptr) : 0;
  r.node     = nodeIdx;

  if (measurementMutex &&
      xSemaphoreTake(measurementMutex, pdMS_TO_TICKS(MEASUREMENT_SNAPSHOT_WAIT_MS)) == pdTRUE) {
    r.z        = plants[nodeIdx].filteredZ;
    r.vpp      = plants[nodeIdx].vpp;
    r.sigmaPct = precisionSigmaPct[nodeIdx];
    r.soil     = (currentSoilPercent >= 0) ? (uint8_t)constrain(currentSoilPercent, 0, 100) : 0xFF;
    r.quality  = (uint8_t)constrain((int)lroundf(plants[nodeIdx].measurementQuality), 0, 100);
    r.gain     = precisionGainIndex[nodeIdx];
    r.method   = methodCode(precisionResolveMethod[nodeIdx]);
    r.flags    = precisionLastSaturated[nodeIdx] ? 0x01 : 0x00;
    xSemaphoreGive(measurementMutex);
  } else {
    return false;
  }

  // A record with no reading in it is not worth a flash write or an upload.
  //
  // This journalled EVERY node on a timer regardless of whether that node had
  // measured anything, so a channel sitting at a refusal code (-1 not yet
  // measured, -3 outside the calibrated range) produced a record whose only
  // content was the absence of a measurement. Those uploaded as
  // impedance_z: null and were 47 % of the live database. They also wear out
  // the flash journal for nothing.
  if (!(isfinite(r.z) && r.z > 0.0f)) return false;

  r.crc = crc16((const uint8_t*)&r, JOURNAL_REC_BYTES - sizeof(uint16_t));

  if (journalMutex && xSemaphoreTake(journalMutex, pdMS_TO_TICKS(400)) != pdTRUE) return false;

  bool okWrite = false;
  if (journalSize() < journalSoftCap) {
    File f = LittleFS.open(JOURNAL_PATH, FILE_APPEND);
    if (f) {
      okWrite = (f.write((const uint8_t*)&r, JOURNAL_REC_BYTES) == JOURNAL_REC_BYTES);
      f.close();
    }
    // A write that fails because the filesystem is full is a LOST READING and
    // has to be counted as one. Previously only the at-cap branch counted, so
    // a full filesystem dropped data invisibly.
    if (!okWrite) journalDropped++;
  } else {
    // Full. Keep the OLDEST data (it is the record of what happened) and count
    // the loss explicitly instead of pretending the reading was stored.
    journalDropped++;
  }

  if (journalMutex) xSemaphoreGive(journalMutex);
  return okWrite;
}

// Which batch the server is currently refusing, how often, and since when.
#define JOURNAL_REJECT_MIN_TRIES   20
#define JOURNAL_REJECT_GIVE_UP_MS  3600000UL
static uint32_t journalRejectOffset  = 0xFFFFFFFFUL;
static uint16_t journalRejectCount   = 0;
static uint32_t journalRejectSinceMs = 0;

// Upload the oldest un-sent batch. Returns true when the watermark advanced.
bool journalUploadBatch() {
  if (WiFi.status() != WL_CONNECTED || !supabaseConfigured()) return false;
  if (journalPendingRecords() == 0) return false;

  JournalRec batch[JOURNAL_BATCH];
  uint16_t n = 0;
  uint32_t startOffset = journalSentOffset;
  // Bytes CONSUMED from the file, which is not the same as bytes uploaded:
  // records that fail CRC are read and discarded. Advancing the watermark by
  // n * 28 instead of by what was actually read left every CRC failure
  // re-presenting the tail of the batch on the next pass, so a single torn
  // record made the device upload duplicate rows on every cycle from then on.
  uint32_t consumed = 0;

  if (journalMutex && xSemaphoreTake(journalMutex, pdMS_TO_TICKS(600)) != pdTRUE) return false;
  {
    File f = LittleFS.open(JOURNAL_PATH, "r");
    if (f && f.seek(startOffset)) {
      while (n < JOURNAL_BATCH && f.available() >= JOURNAL_REC_BYTES) {
        JournalRec r;
        if (f.read((uint8_t*)&r, JOURNAL_REC_BYTES) != JOURNAL_REC_BYTES) break;
        consumed += JOURNAL_REC_BYTES;
        const uint16_t want = crc16((const uint8_t*)&r, JOURNAL_REC_BYTES - sizeof(uint16_t));
        if (want == r.crc) batch[n++] = r;
        // A bad CRC means a torn write; skip that record but keep going so one
        // damaged entry cannot block the whole backlog forever.
      }
    }
    if (f) f.close();
  }
  if (journalMutex) xSemaphoreGive(journalMutex);

  if (n == 0) {
    // Nothing decodable in this window; step past exactly what was read so we
    // cannot spin, and never past records we have not looked at yet.
    const uint32_t step = consumed ? consumed : (uint32_t)JOURNAL_REC_BYTES;
    journalSentOffset = min(journalSentOffset + step, journalSize());
    journalSaveOffset();
    return false;
  }

  // Reconstruct wall-clock time for records captured before NTP was available.
  // The device knows how long ago each was taken (uptime delta), so an offline
  // backlog still lands on the right timestamps once the clock is set.
  const uint32_t nowMs = millis();
  const time_t nowEpoch = networkTimeValid ? time(nullptr) : 0;

  String rows = "[";
  rows.reserve(220 * n + 32);
  uint16_t jEmitted = 0;
  for (uint16_t i = 0; i < n; ++i) {
    const JournalRec& r = batch[i];

    // Records written before the guard in journalAppend() still exist in the
    // backlog; drop them here rather than replaying nulls into the database as
    // it drains. The separator is emitted AFTER this test, not before, or a
    // skipped record would leave a dangling comma and the whole batch would be
    // rejected as malformed JSON.
    if (!(isfinite(r.z) && r.z > 0.0f)) continue;
    if (jEmitted) rows += ',';
    ++jEmitted;

    time_t stamp = (time_t)r.epoch;
    if (stamp <= 1700000000 && nowEpoch > 1700000000) {
      const uint32_t ageMs = (nowMs >= r.uptimeMs) ? (nowMs - r.uptimeMs) : 0;
      stamp = nowEpoch - (time_t)(ageMs / 1000UL);
    }

    rows += "{\"node_index\":" + String(r.node);
    rows += ",\"impedance_z\":";
    rows += String(r.z, 3);
    rows += ",\"soil_moisture\":";
    rows += (r.soil == 0xFF) ? String("null") : String(r.soil);
    rows += ",\"measurement_quality_pct\":" + String(r.quality);
    rows += ",\"raw_vpp_mv\":";
    rows += isfinite(r.vpp) ? String(r.vpp, 3) : String("null");
    rows += ",\"impedance_sigma_pct\":";
    rows += isfinite(r.sigmaPct) ? String(r.sigmaPct, 3) : String("null");
    rows += ",\"precision_gain_index\":" + String(r.gain);
    rows += ",\"resolve_method\":\"" + String(methodName(r.method)) + "\"";
    rows += ",\"adc_saturated\":";
    rows += (r.flags & 0x01) ? "true" : "false";
    rows += ",\"test_frequency_hz\":" + String(cfgDriveHz);
    rows += ",\"precision_calibration_version\":" + String(precisionCalibrationVersion);
    rows += ",\"device_uptime_ms\":" + String(r.uptimeMs);
    rows += ",\"warm_up\":";
    rows += warmUpAt(r.uptimeMs) ? "true" : "false";
    rows += ",\"measured_at\":";
    rows += (stamp > 1700000000) ? ("\"" + isoUtcFromEpoch(stamp) + "\"") : String("null");
    rows += ",\"extra\":{\"backfilled\":true}}";
  }
  rows += "]";

  // The whole batch was records with no reading in it. Nothing to send, but the
  // watermark MUST still advance or these records are re-read forever and the
  // backlog never drains -- the failure mode is a journal that appears stuck.
  if (jEmitted == 0) {
    journalSentOffset = startOffset + consumed;
    journalSaveOffset();
    return true;
  }

  const String body = "{\"p_device_id\":\"" + jsonEscape(String(cloudUUID)) +
                      "\",\"p_device_token\":\"" + jsonEscape(String(cloudToken)) +
                      "\",\"p_rows\":" + rows + "}";

  WiFiClientSecure client;
  HTTPClient https;
  configureSupabaseTLS(client);
  if (!supabaseHttpBegin(https, client, "/rest/v1/rpc/push_device_telemetry")) return false;
  https.addHeader("Content-Type", "application/json");
  https.addHeader("Accept", "application/json");
  addSupabaseAuthHeaders(https);

  const int code = https.POST(body);
  const bool ok = (code >= 200 && code < 300);
  if (!ok) {
    lastCloudError = "backfill HTTP " + String(code) + ": "
                   + (code > 0 ? supabaseErrorBody(https) : String("no response from server"));
  }
  https.end();

  if (!ok) {
    // The watermark stays put, so this batch is retried -- which is right for
    // a dropped link and wrong for a batch the server will never accept. On
    // 10 Sep 2026 one widened CHECK constraint was all that stood between the
    // device and a backlog stuck behind 32 rows for good; a person noticed.
    // An unattended unit has nobody to notice, and everything recorded after
    // the bad batch waits behind it until the journal fills and new readings
    // are dropped instead.
    //
    // So a batch refused outright, repeatedly, for a full hour is stepped
    // over and counted as lost. An hour and 20 refusals, not a handful: a
    // migration in progress can return 400 for a minute, and that must not
    // cost data.
    if (httpRejectIsPermanent(code)) {
      if (journalRejectOffset != startOffset) {
        journalRejectOffset  = startOffset;
        journalRejectCount   = 0;
        journalRejectSinceMs = millis();
      }
      if (journalRejectCount < 0xFFFF) ++journalRejectCount;
      if (journalRejectCount >= JOURNAL_REJECT_MIN_TRIES &&
          (millis() - journalRejectSinceMs) >= JOURNAL_REJECT_GIVE_UP_MS) {
        journalDropped   += jEmitted;
        journalSentOffset = startOffset + consumed;
        journalSaveOffset();
        journalRejectOffset = 0xFFFFFFFFUL;
        journalRejectCount  = 0;
        lastCloudError = "backfill: skipped " + String(jEmitted) +
                         " stored rows the server refused for an hour (HTTP " +
                         String(code) + ")";
        journalRotateIfDrained();
        return true;
      }
    }
    return false;
  }
  journalRejectOffset = 0xFFFFFFFFUL;
  journalRejectCount  = 0;

  journalSentOffset = startOffset + consumed;
  journalSaveOffset();
  journalRotateIfDrained();
  return true;
}

// -------------------------------------------------------------
// Provenance
// -------------------------------------------------------------
// This firmware already refuses to publish a zero in place of a number it
// does not have -- stressJson(), noveltyJson() and plantTrendsJson() all
// send null rather than 0, and that discipline is done.
//
// What null CANNOT say is WHY. "Not enough history yet", "no sensor
// fitted", "sensor reading but unconfirmed", "instrument still warming
// up" and "could not be produced this cycle" all arrive at the dashboard
// as the same four letters, and the dashboard has been reconstructing the
// difference from companion fields scattered across the row. That guess is
// where invented numbers have come from every single time.
//
// One object, one word per quantity. The cloud reads the word; it never
// infers. temperature_source proved the pattern -- this generalises it.
//
//   "measured"    came off the ADC this cycle
//   "derived"     computed from measurements, every input valid
//   "degraded"    produced, but an input was unconfirmed or substituted
//   "warming_up"  instrument inside WARMUP_SETTLE_MS -- see the gate above
//   "not_yet"     needs more history than exists so far
//   "no_sensor"   hardware not fitted
//   "unavailable" could not be produced this cycle
static String provenanceJson(uint8_t n, bool zValid, bool zComp25Valid, uint32_t uptimeMs) {
  if (n >= MAX_PLANTS) return String("{}");
  const bool warm = warmUpAt(uptimeMs);

  // Impedance itself. Warm-up does not make it absent, it makes it worse --
  // so the value still ships and the word says how much to trust it.
  const char* zSrc = !zValid ? "unavailable" : (warm ? "warming_up" : "measured");

  // 25 C-referred impedance is only a real correction if a human confirmed
  // the thermistor is physically fitted. An unconfirmed NTC once read a
  // rock-steady 64.5 C and inflated this field by 79 %; it passed every
  // finite/stability check there is. Hence "degraded", never "derived".
  const char* zcSrc;
  if (!zComp25Valid)                                    zcSrc = "unavailable";
  else if (!cfgTempSensorFitted)                        zcSrc = "degraded";
  else if (temperatureSource == "ntc_a3")               zcSrc = "derived";
  else                                                  zcSrc = "degraded";

  const char* tSrc;
  if (temperatureSource == "ntc_a3")                    tSrc = "measured";
  else if (temperatureSource == "manual")               tSrc = "degraded";
  else if (temperatureSource == "unconfirmed")          tSrc = "degraded";
  else                                                  tSrc = "no_sensor";

  const char* stressSrc = (baselineCount[n] < BASELINE_MIN_SAMPLES) ? "not_yet"
                        : (warm ? "warming_up" : "derived");
  const char* novSrc    = (mlSamples[n] < ML_MIN_LEARN) ? "not_yet" : "derived";
  const char* soilSrc   = soilSensorPresent ? "measured" : "no_sensor";

  String j = "{\"impedance_ohm\":\"";        j += zSrc;
  j += "\",\"impedance_z_comp25\":\"";       j += zcSrc;
  j += "\",\"temperature_c\":\"";            j += tSrc;
  j += "\",\"stress_pct\":\"";               j += stressSrc;
  j += "\",\"novelty\":\"";                  j += novSrc;
  j += "\",\"soil_moisture\":\"";            j += soilSrc;
  j += "\"}";
  return j;
}

void pushTelemetryToSupabase() {
  lastTelemetryHttpCode = 0;
  lastTelemetryError = "";
  // cloudTelemetryAttempts counts HTTP POSTS, not invocations. Counting every
  // call made "5001 attempts / 1430 successes" look like a flaky network when
  // in fact nothing had been posted for 95 minutes.
  if (!cloudSync || WiFi.status() != WL_CONNECTED || !supabaseConfigured()) {
    telemetryState = (!cloudSync || !supabaseConfigured()) ? TELE_NOT_CONFIGURED : TELE_OFFLINE;
    return;
  }

  struct TelemetrySnapshot {
    float z, vpp, soil, anomaly, quality, matchedOhms, matchErrorPct;
    uint8_t gain;
    bool calculating;
    time_t measuredEpoch;
    uint32_t uptime;
    // accuracy engine
    float noise, sigmaOhm, sigmaPct, snrDb;
    float zComp25, contactQuality, electrodeDrift;
    bool saturated;
    const char* resolveMethod;
    uint32_t seq;            // identity of the measurement, for de-duplication
  } snap[MAX_PLANTS] = {};

  const uint8_t count = min<uint8_t>(numActivePlants, MAX_PLANTS);
  if (!measurementMutex || xSemaphoreTake(measurementMutex, pdMS_TO_TICKS(MEASUREMENT_SNAPSHOT_WAIT_MS)) != pdTRUE) return;
  for (uint8_t i = 0; i < count; ++i) {
    snap[i].z = plants[i].filteredZ;
    snap[i].vpp = plants[i].vpp;
    snap[i].soil = currentSoilPercent;
    snap[i].anomaly = plants[i].anomalyScore;
    snap[i].quality = plants[i].measurementQuality;
    snap[i].gain = precisionGainIndex[i];
    snap[i].matchedOhms = precisionLastMatchedOhms[i];
    snap[i].matchErrorPct = precisionLastMatchErrorPct[i];
    snap[i].calculating = plants[i].isCalculating;
    snap[i].measuredEpoch = lastMeasurementEpoch[i];
    snap[i].uptime = millis();
    snap[i].seq = precisionMeasurementSequence[i];

    snap[i].noise          = plants[i].measurementNoiseMv;
    snap[i].sigmaOhm       = precisionSigmaOhm[i];
    snap[i].sigmaPct       = precisionSigmaPct[i];
    snap[i].snrDb          = precisionSnrDb[i];
    snap[i].zComp25        = precisionZComp25[i];
    snap[i].contactQuality = contactQualityPct[i];
    snap[i].electrodeDrift = electrodeDriftPct[i];
    snap[i].saturated      = precisionLastSaturated[i];
    snap[i].resolveMethod  = precisionResolveMethod[i] ? precisionResolveMethod[i] : "reject";
  }
  xSemaphoreGive(measurementMutex);

  String rows = "[";
  // Each row is now ~700 bytes with the accuracy fields (was ~350). Reserving
  // up front avoids repeated heap reallocation of a growing String on the
  // cloud task, which is the classic route to fragmentation on ESP32.
  rows.reserve(768 * MAX_PLANTS + 64);
  uint8_t emitted = 0;
  // Recorded only after the server confirms the write -- a failed POST must
  // leave the sequence unmarked so the reading is retried or journalled.
  uint32_t sentSeq[MAX_PLANTS] = {};
  bool     sentAny[MAX_PLANTS] = {};
  for (uint8_t i = 0; i < count; ++i) {
    const bool zValid = !snap[i].calculating && isfinite(snap[i].z) && snap[i].z > 0.0f;
    // Do not upload a row with no reading in it.
    //
    // This used to push a row on every cycle regardless, with impedance_z as
    // null whenever the channel was mid-calculation, out of calibrated range
    // or simply not measured yet. Measured against the live database: 27,842
    // of 59,183 rows in 24 hours -- 47 % -- carried a null impedance. They
    // cost storage and bandwidth, they gap the chart, and a null read back as
    // a number is 0, which is how the dashboard came to plot a price of zero
    // and report -100 %. A row with nothing measured is not data.
    if (!zValid) continue;
    // Already delivered. The push interval is shorter than the measurement
    // cadence, so without this the same reading goes up two or three times
    // and every average over the table is silently weighted by how long a
    // node happened to sit on one value.
    if (lastPushedSeqValid[i] && lastPushedSeq[i] == snap[i].seq) continue;
    if (emitted) rows += ',';
    ++emitted;
    sentSeq[i] = snap[i].seq;
    sentAny[i] = true;
    const bool vppValid = isfinite(snap[i].vpp) && snap[i].vpp > 0.0f;
    const bool qValid = isfinite(snap[i].quality) && snap[i].quality > 0.0f;
    rows += "{\"node_index\":" + String(i);
    rows += ",\"impedance_z\":";
    rows += String(snap[i].z, 3);
    // Membrane capacitance and phase were hardcoded null here, exactly as they
    // were in the local /data builder. The dispersion sweep has been computing
    // them since the fixture work; nothing ever sent them to the cloud.
    rows += ",\"capacitance_cm\":";
    rows += (isfinite(tissueCnF[i]) && tissueCnF[i] > 0.0f) ? String(tissueCnF[i], 3) : String("null");
    rows += ",\"phase_angle\":";
    rows += isfinite(tissuePhaseDeg[i]) ? String(tissuePhaseDeg[i], 2) : String("null");
    rows += ",\"soil_moisture\":";
    rows += (snap[i].soil >= 0.0f) ? String((int)roundf(snap[i].soil)) : String("null");
    rows += ",\"anomaly_score\":" + String(zValid && isfinite(snap[i].anomaly) ? snap[i].anomaly : 0.0f, 1);
    rows += ",\"z200\":null,\"z5k\":null,\"z50k\":null";
    rows += ",\"raw_vpp_mv\":";
    rows += vppValid ? String(snap[i].vpp, 3) : String("null");
    rows += ",\"raw_vpp_counts\":";
    rows += vppValid ? String((int)lroundf(snap[i].vpp / precisionMvPerCount(snap[i].gain))) : String("null");
    rows += ",\"test_frequency_hz\":" + String(cfgDriveHz);
    rows += ",\"measurement_quality_pct\":";
    rows += qValid ? String(snap[i].quality, 1) : String("null");
    rows += ",\"precision_gain_index\":" + String(snap[i].gain);
    rows += ",\"precision_calibration_version\":" + String(precisionCalibrationVersion);
    // These two columns exist in schema v3. Under the previous migration they
    // were silently discarded by jsonb_to_recordset on every push.
    rows += ",\"calibration_reference_ohms\":";
    rows += (isfinite(snap[i].matchedOhms) && snap[i].matchedOhms > 0.0f)
              ? String(snap[i].matchedOhms, 1) : String("null");
    rows += ",\"calibration_match_error_pct\":";
    rows += (isfinite(snap[i].matchErrorPct) && snap[i].matchedOhms > 0.0f)
              ? String(snap[i].matchErrorPct, 3) : String("null");

    // --- accuracy engine ---------------------------------------------
    rows += ",\"noise_mv\":";
    rows += isfinite(snap[i].noise) ? String(snap[i].noise, 4) : String("null");
    rows += ",\"impedance_sigma_ohm\":";
    rows += isfinite(snap[i].sigmaOhm) ? String(snap[i].sigmaOhm, 3) : String("null");
    rows += ",\"impedance_sigma_pct\":";
    rows += isfinite(snap[i].sigmaPct) ? String(snap[i].sigmaPct, 3) : String("null");
    rows += ",\"snr_db\":";
    rows += isfinite(snap[i].snrDb) ? String(snap[i].snrDb, 2) : String("null");
    rows += ",\"resolve_method\":\"" + String(snap[i].resolveMethod) + "\"";
    // Calibration-fit diagnostics ride in the schema's `extra` jsonb column,
    // so no migration is needed to start recording them.
    // The diagnostic part of `extra` (trends, diagnosis, novelty, provenance)
    // is about 1 kB and changes slowly, so it goes up once a minute per
    // channel; rows in between carry only what the dashboard reads live.
    static uint32_t lastFullExtraMs[MAX_PLANTS] = {};
    const bool fullExtra = lastFullExtraMs[i] == 0 || (millis() - lastFullExtraMs[i]) >= 60000UL;
    if (fullExtra) lastFullExtraMs[i] = millis();
    rows += ",\"extra\":{\"full\":" + String(fullExtra ? "true" : "false");
    rows += ",\"cal_model\":\"" + String(precisionModelName(precisionModelKind[i])) + "\"";
    rows += ",\"cal_points\":" + String(precisionModelPoints[i]);
    rows += ",\"cal_rms_pct\":";
    rows += isfinite(precisionModelRmsPct[i]) ? String(precisionModelRmsPct[i], 2) : String("null");
    // Per-plant trend fields. These are what the crop thresholds are scored
    // against -- absolute ohms are not comparable between plants.
    if (fullExtra) {
    rows += ",\"baseline_ohm\":";
    rows += (baselineZ[i] > 0.0f) ? String(baselineZ[i], 1) : String("null");
    rows += ",\"baseline_samples\":" + String(baselineCount[i]);
    rows += ",\"stress_pct\":";
    rows += stressJson(i);
    rows += ",\"diurnal_amp_pct\":";
    rows += (diurnalAmpPct[i] > 0.0f) ? String(diurnalAmpPct[i], 2) : String("null");
    rows += plantTrendsJson(i);
    }
    // The device already decides what it thinks is wrong, using features the
    // cloud never sees. Sending only the raw numbers meant the dashboard had
    // to guess at a verdict from absolute ohms -- which is the one metric the
    // drift and the weather damage most. Send the verdict itself.
    if (fullExtra) rows += ",\"diagnosis\":\"" + String(dxName(plantDx[i])) + "\"";
    // The plain-word status, exactly as the device page shows it, so the
    // website repeats the device's verdict and never works out its own.
    rows += ",\"status\":" + plainStatusJson(i, snap[i].z);
    if (fullExtra) {
    rows += ",\"diagnosis_conf_pct\":";
    rows += isfinite(plantDxConf[i]) ? String(plantDxConf[i], 1) : String("null");
    rows += ",\"novelty\":";
    rows += noveltyJson(i);
    rows += ",\"ml_samples\":" + String(mlSamples[i]);
    rows += ",\"ml_ready\":" + String(mlSamples[i] >= ML_MIN_LEARN ? "true" : "false");
    rows += ",\"soil_present\":";
    rows += soilSensorPresent ? "true" : "false";
    }
    {
      // Median of the last 10 readings, and whether this reading lies outside
      // the span of the calibration resistors (extrapolated, less precise).
      const float med = medianOfLast(i);
      rows += ",\"z_median10\":" + (isfinite(med) ? String(med, 1) : String("null"));
      rows += ",\"z_median_n\":" + String((int)medCount[i]);
      // On-device AI: unusual-reading score (null while still learning).
      rows += ",\"ai_score\":" + (isfinite(aiScore[i]) ? String(aiScore[i], 2) : String("null"));
      rows += ",\"ai_hours_ready\":" + String(aiReadyHours(i));
      rows += ",\"ai_hour_n\":" + String((int)aiModel[i][(uint8_t)aiHourNow[i] % 24].n);
      aiMaybeSave();
      float vLo = 0, vHi = 0, rLo = 0, rHi = 0;
      if (zValid && fixtureLiveSpan(i, vLo, vHi, rLo, rHi)) {
        const bool out = snap[i].z > rHi || snap[i].z < rLo;
        rows += ",\"out_of_cal\":" + String(out ? "true" : "false");
        rows += ",\"cal_min_ohm\":" + String(rLo, 0);
        rows += ",\"cal_max_ohm\":" + String(rHi, 0);
      }
    }
    // Air beside the plant, from the SHT41, so the cloud record holds every
    // measurement the device takes and not only the ones on its own page.
    if (sht41Present && isfinite(airTempC) && isfinite(airRhPct)) {
      const float es = 0.6108f * expf(17.27f * airTempC / (airTempC + 237.3f));
      rows += ",\"air_temp_c\":" + String(airTempC, 2);
      rows += ",\"air_rh_pct\":" + String(airRhPct, 1);
      rows += ",\"air_vpd_kpa\":" + String(es * (1.0f - airRhPct / 100.0f), 3);
    }
    if (fullExtra)
      rows += ",\"provenance\":" + provenanceJson(
                i, zValid, zValid && isfinite(snap[i].zComp25), snap[i].uptime);
    rows += "}";
    rows += ",\"adc_saturated\":";
    rows += snap[i].saturated ? "true" : "false";
    rows += ",\"contact_quality_pct\":";
    rows += isfinite(snap[i].contactQuality) ? String(snap[i].contactQuality, 1) : String("null");
    rows += ",\"electrode_drift_pct\":";
    rows += isfinite(snap[i].electrodeDrift) ? String(snap[i].electrodeDrift, 2) : String("null");

    // Temperature is reported honestly: source "none" until a sensor exists,
    // with impedance_z_comp25 equal to the raw value rather than a guess.
    rows += ",\"temperature_c\":";
    rows += isfinite(currentTemperatureC) ? String(currentTemperatureC, 2) : String("null");
    rows += ",\"temperature_source\":\"" + temperatureSource + "\"";
    rows += ",\"temp_coeff_per_c\":" + String(tempCoeffPerC, 4);
    rows += ",\"impedance_z_comp25\":";
    rows += (zValid && isfinite(snap[i].zComp25)) ? String(snap[i].zComp25, 3) : String("null");
    if (snap[i].measuredEpoch > 1700000000) rows += ",\"measured_at\":\"" + isoUtcFromEpoch(snap[i].measuredEpoch) + "\"";
    else rows += ",\"measured_at\":null";
    rows += ",\"device_uptime_ms\":" + String(snap[i].uptime);
    rows += ",\"warm_up\":";
    rows += warmUpAt(snap[i].uptime) ? "true" : "false";
    rows += "}";
  }
  rows += "]";

  // Nothing worth sending. Still not an error and still not retried -- a
  // rejected reading must never be uploaded -- but no longer SILENT. One such
  // cycle is routine (mid-calibration, probe out of range, warming up);
  // hundreds in a row means the instrument has stopped measuring, and that
  // must be visible without reading the ADC by hand.
  if (emitted == 0) {
    telemetryNoDataCycles++;
    telemetryState = TELE_NO_VALID_READ;
    float off = NAN;
    bool edc = false;
    for (uint8_t k = 0; k < min<uint8_t>(numActivePlants, MAX_PLANTS) && !edc; ++k) edc = afeElectrodeDc(k, off);
    deviceAfeOffsetMv = off;
    if (edc) {
      deviceStatusCode = "electrode_dc";
      lastTelemetryError = "amplifier saturated: the needles make their own voltage (" +
                           String(off, 0) + " mV at the amplifier output)";
    } else {
      deviceStatusCode = "no_valid_reading";
      lastTelemetryError = "no node produced a valid reading";
    }
    return;
  }
  telemetryNoDataCycles = 0;
  deviceStatusCode = "ok";
  cloudTelemetryAttempts++;

  String body = "{\"p_device_id\":\"" + jsonEscape(String(cloudUUID)) +
                "\",\"p_device_token\":\"" + jsonEscape(String(cloudToken)) +
                "\",\"p_rows\":" + rows + "}";

  WiFiClientSecure client;
  HTTPClient https;
  configureSupabaseTLS(client);
  if (!supabaseHttpBegin(https, client, "/rest/v1/rpc/push_device_telemetry")) {
    lastTelemetryHttpCode = -1;
    lastCloudHttpCode = -1;
    lastTelemetryError = "HTTPS begin failed for push_device_telemetry.";
    lastCloudError = lastTelemetryError;
    return;
  }
  https.addHeader("Content-Type", "application/json");
  https.addHeader("Accept", "application/json");
  addSupabaseAuthHeaders(https);
  const int code = https.POST(body);
  lastTelemetryHttpCode = code;
  lastCloudHttpCode = code;
  if (code >= 200 && code < 300) {
    lastTelemetryError = "";
    lastCloudError = "";
    lastCloudTransport = PLANTAE_ALLOW_INSECURE_TLS ? "tls_insecure" : "tls_verified";
    lastCloudRxAt = millis();
    lastTelemetrySuccessAt = millis();
    lastPushOkMs = millis();
    for (uint8_t i = 0; i < MAX_PLANTS; ++i) {
      if (sentAny[i]) { lastPushedSeq[i] = sentSeq[i]; lastPushedSeqValid[i] = true; }
    }
    cloudTelemetrySuccesses++;
    telemetryState = TELE_OK;
  } else {
    lastTelemetryError = "HTTP " + String(code) + ": " + supabaseErrorBody(https);
    lastCloudError = lastTelemetryError;
    telemetryState = TELE_ERROR;
  }
  https.end();
}

// Report liveness, firmware build and node count.
//
// Without this, list_my_plantae_devices() returns null firmware_version and
// node_count, and the dashboard fleet card can only infer "online" from
// telemetry arriving -- which is wrong while cloud sync is off or every node
// is mid-calibration.
bool sendDeviceHeartbeat() {
  if (WiFi.status() != WL_CONNECTED || !supabaseConfigured()) return false;

  const String body = "{\"p_device_id\":\"" + jsonEscape(String(cloudUUID)) +
                      "\",\"p_device_token\":\"" + jsonEscape(String(cloudToken)) +
                      "\",\"p_info\":{\"firmware_version\":\"" + String(PLANTAE_FIRMWARE_VERSION) +
                      "\",\"node_count\":" + String(numActivePlants) +
                      ",\"status\":\"" + deviceStatusCode + "\"" +
                      ",\"afe_offset_mv\":" + (isfinite(deviceAfeOffsetMv) ? String(deviceAfeOffsetMv, 0) : String("null")) +
                      ",\"uptime_s\":" + String(millis() / 1000UL) +
                      ",\"restart_reason\":\"" + jsonEscape(bootRestartWhy) + "\"}}";

  WiFiClientSecure client;
  HTTPClient https;
  configureSupabaseTLS(client);
  if (!supabaseHttpBegin(https, client, "/rest/v1/rpc/device_heartbeat")) return false;

  https.addHeader("Content-Type", "application/json");
  https.addHeader("Accept", "application/json");
  addSupabaseAuthHeaders(https);

  const int code = https.POST(body);
  const bool ok = (code >= 200 && code < 300);
  if (ok) lastHeartbeatAt = millis();
  https.end();
  return ok;
}

// Back the 16-point reference curve up to Supabase.
//
// Calibration currently lives only in ESP32 NVS. Reflashing with erase, or
// swapping the board, destroys hours of careful reference-resistor work with
// no way to recover it. push_device_calibration() upserts by
// (device_id, node_index, point_index), so repeated uploads are cheap.
bool pushCalibrationToSupabase() {
  if (WiFi.status() != WL_CONNECTED || !supabaseConfigured()) return false;

  String points = "[";
  points.reserve(160 * MAX_PLANTS * PRECISION_MIN_CAL_POINTS + 64);
  bool first = true;
  uint16_t written = 0;

  for (uint8_t n = 0; n < MAX_PLANTS; ++n) {
    for (uint8_t i = 0; i < PRECISION_POINTS; ++i) {
      const float v = precisionVppMv[n][i];
      if (!(isfinite(v) && v >= PRECISION_MIN_VPP_MV)) continue;

      if (!first) points += ',';
      first = false;

      points += "{\"node_index\":" + String(n);
      points += ",\"point_index\":" + String(i);
      points += ",\"reference_ohms\":" + String(precisionOhms[i], 1);
      points += ",\"vpp_mv\":" + String(v, 4);
      points += ",\"noise_mv\":";
      points += isfinite(precisionNoiseMv[n]) ? String(precisionNoiseMv[n], 4) : String("null");
      points += ",\"quality_pct\":";
      points += isfinite(precisionQuality[n]) ? String(precisionQuality[n], 1) : String("null");
      points += ",\"gain_index\":" + String(precisionGainIndex[n]);
      points += ",\"temperature_c\":";
      points += isfinite(currentTemperatureC) ? String(currentTemperatureC, 2) : String("null");
      points += ",\"calibration_version\":" + String(precisionCalibrationVersion);
      points += "}";
      written++;
    }
  }
  points += "]";

  if (written == 0) return false;

  const String body = "{\"p_device_id\":\"" + jsonEscape(String(cloudUUID)) +
                      "\",\"p_device_token\":\"" + jsonEscape(String(cloudToken)) +
                      "\",\"p_points\":" + points + "}";

  WiFiClientSecure client;
  HTTPClient https;
  configureSupabaseTLS(client);
  if (!supabaseHttpBegin(https, client, "/rest/v1/rpc/push_device_calibration")) {
    lastCloudError = "HTTPS begin failed for push_device_calibration.";
    return false;
  }
  https.addHeader("Content-Type", "application/json");
  https.addHeader("Accept", "application/json");
  addSupabaseAuthHeaders(https);

  const int code = https.POST(body);
  const bool ok = (code >= 200 && code < 300);
  if (!ok) {
    lastCloudError = "calibration upload HTTP " + String(code) + ": " + supabaseErrorBody(https);
  } else {
    lastCalibrationUploadAt = millis();
  }
  https.end();
  return ok;
}

bool pullTelemetryFromSupabase() {
  lastTelemetryHttpCode = 0;
  lastTelemetryError = "";
  lastCloudPayload = "[]";

  if (WiFi.status() != WL_CONNECTED || !supabaseConfigured()) {
    return false;
  }

  String rpcPath = "/rest/v1/rpc/get_device_telemetry";
  String body = "{\"p_device_id\":\"" + jsonEscape(String(cloudUUID)) +
                "\",\"p_device_token\":\"" + jsonEscape(String(cloudToken)) +
                "\",\"p_limit\":8}";

  ensureNetworkTime();
  if (!networkTimeValid) {
    lastCloudTransport = "ntp_failed";
    lastTelemetryError = "NTP time is not synchronized yet.";
    return false;
  }

  WiFiClientSecure client;
  configureSupabaseTLS(client);
  HTTPClient https;

  if (!supabaseHttpBegin(https, client, rpcPath.c_str())) {
    lastTelemetryHttpCode = -1;
    lastTelemetryError = "HTTPS begin failed for get_device_telemetry.";
    return false;
  }

  https.addHeader("Content-Type", "application/json");
  https.addHeader("Accept", "application/json");
  addSupabaseAuthHeaders(https);

  int code = https.POST(body);
  lastTelemetryHttpCode = code;
  lastCloudHttpCode = code;

  if (code >= 200 && code < 300) {
    lastCloudPayload = https.getString();
    if (lastCloudPayload.length() > 12000) {
      lastCloudPayload = lastCloudPayload.substring(0, 12000);
    }
    lastCloudRxAt = millis();
    https.end();
    return true;
  }

  lastTelemetryError = supabaseErrorBody(https);
  https.end();
  return false;
}


String extractJsonStringField(const String& json, const String& field) {
  String needle = String("\"") + field + "\":";
  int p = json.indexOf(needle);
  if (p < 0) return "";
  p += needle.length();
  while (p < (int)json.length() && json[p] == ' ') p++;
  if (p >= (int)json.length() || json[p] != '"') return "";
  p++;
  String out;
  out.reserve(96);
  bool esc = false;
  for (; p < (int)json.length(); p++) {
    char c = json[p];
    if (esc) { out += c; esc = false; continue; }
    if (c == '\\') { esc = true; continue; }
    if (c == '"') break;
    out += c;
  }
  return out;
}

String extractJsonObjectField(const String& json, const String& field) {
  String needle = String("\"") + field + "\":";
  int p = json.indexOf(needle);
  if (p < 0) return "{}";
  p += needle.length();
  while (p < (int)json.length() && json[p] == ' ') p++;
  if (p >= (int)json.length() || json[p] != '{') return "{}";
  int start = p;
  int depth = 0;
  bool inString = false;
  bool esc = false;
  for (; p < (int)json.length(); p++) {
    char c = json[p];
    if (inString) {
      if (esc) esc = false;
      else if (c == '\\') esc = true;
      else if (c == '"') inString = false;
      continue;
    }
    if (c == '"') { inString = true; continue; }
    if (c == '{') depth++;
    else if (c == '}') {
      depth--;
      if (depth == 0) return json.substring(start, p + 1);
    }
  }
  return "{}";
}

String extractJsonScalar(const String& json, const String& field) {
  String needle = String("\"") + field + "\":";
  int p = json.indexOf(needle);
  if (p < 0) return "";
  p += needle.length();
  while (p < (int)json.length() && json[p] == ' ') p++;
  int start = p;
  if (p < (int)json.length() && json[p] == '"') {
    return extractJsonStringField(json, field);
  }
  // A bare scalar cannot contain a quote, so the string-state tracking this
  // loop used to carry was dead weight -- and the compiler said so.
  while (p < (int)json.length()) {
    const char c = json[p];
    if (c == ',' || c == '}' || c == ']') break;
    p++;
  }
  String out = json.substring(start, p);
  out.trim();
  return out;
}

bool executeCloudCommand(const String& command, const String& payload, String& result) {
  String cmd = command;
  cmd.trim();
  cmd.toLowerCase();
  result = "unknown command";

  if (cmd == "set_cloud_sync") {
    String value = extractJsonScalar(payload, "enabled");
    cloudSync = (value == "true" || value == "1");
    if (nvsLock()) {
      prefs.begin("plantae_sys", false);
      prefs.putBool("c_sync", cloudSync);
      prefs.end();
      nvsUnlock();
    }
    result = cloudSync ? "cloud_sync=true" : "cloud_sync=false";
    return true;
  }

  if (cmd == "set_demo_mode") {
    result = "disabled_in_precision_hardware_build";
    return false;
  }

  if (cmd == "set_log_interval") {
    String value = extractJsonScalar(payload, "seconds");
    unsigned long seconds = (unsigned long) value.toInt();
    if (seconds < 1 || seconds > 60) { result = "seconds must be 1..60"; return false; }
    flashLogIntervalMs = seconds * 1000UL;
    if (nvsLock()) {
      prefs.begin("plantae_sys", false);
      prefs.putULong("flash_int", flashLogIntervalMs);
    prefs.putULong("push_int", cloudPushIntervalMs);
      prefs.end();
      nvsUnlock();
    }
    result = "log_interval=" + String(seconds) + "s";
    return true;
  }

  if (cmd == "set_soil_calibration") {
    String dry = extractJsonScalar(payload, "dry");
    String wet = extractJsonScalar(payload, "wet");
    if (dry.length() == 0 || wet.length() == 0) { result = "dry and wet required"; return false; }
    const int newDry = constrain(dry.toInt(), -32768, 32767);
    const int newWet = constrain(wet.toInt(), -32768, 32767);
    // Equal endpoints make the moisture scale degenerate; reject with a reason
    // rather than accepting a calibration that silently disables the sensor.
    if (newDry == newWet) { result = "dry and wet must differ"; return false; }
    soilDryRaw = newDry;
    soilWetRaw = newWet;
    if (nvsLock()) {
      prefs.begin("plantae_sys", false);
      prefs.putInt("soil_dry", soilDryRaw);
      prefs.putInt("soil_wet", soilWetRaw);
      prefs.end();
      nvsUnlock();
    }
    result = "soil calibration updated";
    return true;
  }

  if (cmd == "set_alpha") {
    String value = extractJsonScalar(payload, "alpha");
    float a = value.toFloat();
    if (a < 0.01f || a > 0.99f) { result = "alpha must be 0.01..0.99"; return false; }
    ewmaAlpha = a;
    if (nvsLock()) {
      prefs.begin("plantae_sys", false);
      prefs.putFloat("alpha", ewmaAlpha);
      prefs.end();
      nvsUnlock();
    }
    result = "alpha=" + String(ewmaAlpha, 2);
    return true;
  }

  // Temperature coefficient for the compensation model, and an optional
  // externally-supplied temperature. Until a sensor is fitted this is the only
  // way to make impedance_z_comp25 meaningful, and it stays explicitly
  // attributed via temperature_source = "manual".
  if (cmd == "set_temp_coeff") {
    const String coeff = extractJsonScalar(payload, "coeff_per_c");
    const String tempC = extractJsonScalar(payload, "temperature_c");
    bool changed = false;

    if (coeff.length() > 0) {
      const float c = coeff.toFloat();
      if (!isfinite(c) || c < -0.1f || c > 0.1f) {
        result = "coeff_per_c must be between -0.1 and 0.1";
        return false;
      }
      tempCoeffPerC = c;
      changed = true;
    }

    if (tempC.length() > 0) {
      const float t = tempC.toFloat();
      if (!isfinite(t) || t < -40.0f || t > 85.0f) {
        result = "temperature_c must be between -40 and 85";
        return false;
      }
      currentTemperatureC = t;
      temperatureSource = "manual";
      changed = true;
    }

    if (!changed) { result = "nothing to set"; return false; }
    result = "temp_coeff=" + String(tempCoeffPerC, 4) +
             " temp=" + (isfinite(currentTemperatureC)
                          ? String(currentTemperatureC, 2) : String("none"));
    return true;
  }

  if (cmd == "set_node_count") {
    const String value = extractJsonScalar(payload, "count");
    const int n = value.toInt();
    if (n < 1 || n > MAX_PLANTS) {
      result = "count must be 1.." + String(MAX_PLANTS);
      return false;
    }
    for (int i = 0; i < n; ++i) {
      if (!plantGpioIsSafe(plants[i].gpio)) {
        result = "node " + String(i + 1) + " uses a reserved GPIO on this build";
        return false;
      }
    }
    if (measurementMutex && xSemaphoreTake(measurementMutex, pdMS_TO_TICKS(300)) == pdTRUE) {
      numActivePlants = (uint8_t)n;
      if (activePlantIndex >= numActivePlants) activePlantIndex = 0;
      xSemaphoreGive(measurementMutex);
    } else {
      result = "measurement engine busy";
      return false;
    }
    result = "active_nodes=" + String(n);
    return true;
  }

  if (cmd == "clear_calibration") {
    const String value = extractJsonScalar(payload, "node");
    const int n = value.toInt();
    if (value.length() == 0 || n < 0 || n >= MAX_PLANTS) {
      result = "node must be 0.." + String(MAX_PLANTS - 1);
      return false;
    }
    for (uint8_t i = 0; i < PRECISION_POINTS; ++i) {
      precisionVppMv[n][i] = 0.0f;
      savePrecisionCalibrationPoint((uint8_t)n, i, 0.0f);
    }
    // The same omission the web handler had and lost on 5 Sep 2026: with the
    // anchors gone but the fitted model still live, the device goes on quoting
    // resistances from a curve that has just been deleted. Refit against the
    // empty set, which resets the model, exactly as /clear_precision_cal does.
    precisionFilteredZ[n] = 0.0f;
    precisionLastVpp[n]   = 0.0f;
    precisionNoiseMv[n]   = 0.0f;
    precisionQuality[n]   = 0.0f;
    precisionAuditCurve((uint8_t)n);
    precisionFitModel((uint8_t)n);
    precisionUpdateCalibrationCount((uint8_t)n);
    precisionResetRHistory((uint8_t)n);
    precisionLastMatchedOhms[n]   = 0.0f;
    precisionLastMatchErrorPct[n] = NAN;
    precisionResolveMethod[n]     = "reject";
    resetElectrodeTracking((uint8_t)n);
    result = "calibration cleared for node " + String(n);
    return true;
  }

  // Forget what the on-device AI learned (new plant, clips moved for good).
  // A plant number out of range is refused: falling back to plant 1 would
  // erase the wrong plant's learning.
  if (cmd == "ai_reset") {
    int node = extractJsonScalar(payload, "node").toInt();
    if (node < 0 || node >= MAX_PLANTS) { result = "node must be 0.." + String(MAX_PLANTS - 1); return false; }
    aiReset((uint8_t)node);
    result = "AI model cleared for node " + String(node);
    return true;
  }

  // The website's "This plant is healthy now": same rule as the device page,
  // so it refuses until enough steady readings exist.
  if (cmd == "set_healthy_ref") {
    int node = extractJsonScalar(payload, "node").toInt();
    if (node < 0 || node >= MAX_PLANTS) { result = "node must be 0.." + String(MAX_PLANTS - 1); return false; }
    String clr = extractJsonScalar(payload, "clear");
    if (clr == "true" || clr == "1") {
      statusRefRaw[node] = 0.0f; statusRefComp[node] = 0.0f;
      saveStatusRef();
      result = "healthy level cleared for node " + String(node);
      return true;
    }
    if (statusSmoothN[node] < STATUS_MIN_READINGS || !(statusSmoothRaw[node] > 0.0f)) {
      result = "not enough steady readings yet";
      return false;
    }
    statusRefRaw[node]  = statusSmoothRaw[node];
    statusRefComp[node] = (statusCompN[node] >= STATUS_MIN_READINGS) ? statusSmoothComp[node] : 0.0f;
    saveStatusRef();
    result = "healthy level " + String(statusRefRaw[node], 0) + " ohm for node " + String(node);
    return true;
  }

  // The website's "Soil feels dry / wet": what the grower felt in the pot.
  if (cmd == "soil_answer") {
    String st = extractJsonScalar(payload, "state");
    st.toLowerCase();
    if (st == "dry")        { soilAnswer = 1; soilAnswerAtMs = millis(); }
    else if (st == "wet")   { soilAnswer = 2; soilAnswerAtMs = millis(); }
    else if (st == "clear") { soilAnswer = 0; }
    else { result = "state must be dry, wet or clear"; return false; }
    result = "soil=" + st;
    return true;
  }

  if (cmd == "request_calibration_upload") {
    // Handled by the cloud worker on its next pass; acknowledged here so the
    // command does not sit in the queue being retried.
    calibrationUploadRequested = true;
    result = "calibration upload queued";
    return true;
  }

  if (cmd == "reboot") {
    result = "rebooting";
    return true;
  }

  return false;
}

bool acknowledgeDeviceCommand(const String& commandId, const String& result) {
  lastCommandHttpCode = 0;
  lastCommandError = "";

  if (WiFi.status() != WL_CONNECTED || !supabaseConfigured() || commandId.length() < 10) {
    return false;
  }

  String rpcPath = "/rest/v1/rpc/ack_device_command";
  String body = "{\"p_device_id\":\"" + jsonEscape(String(cloudUUID)) +
                "\",\"p_device_token\":\"" + jsonEscape(String(cloudToken)) +
                "\",\"p_command_id\":\"" + jsonEscape(commandId) +
                "\",\"p_result\":\"" + jsonEscape(result) + "\"}";

  WiFiClientSecure client;
  configureSupabaseTLS(client);
  HTTPClient https;

  if (!supabaseHttpBegin(https, client, rpcPath.c_str())) {
    lastCommandHttpCode = -1;
    lastCommandError = "HTTPS begin failed for ack_device_command.";
    return false;
  }

  https.addHeader("Content-Type", "application/json");
  https.addHeader("Accept", "application/json");
  addSupabaseAuthHeaders(https);

  int code = https.POST(body);
  lastCommandHttpCode = code;
  lastCloudHttpCode = code;

  if (code < 200 || code >= 300) {
    lastCommandError = supabaseErrorBody(https);
  }

  https.end();
  return code >= 200 && code < 300;
}


bool pollDeviceCommandsFromSupabase() {
  lastCommandHttpCode = 0;
  cloudCommandAttempts++;
  lastCommandError = "";

  if (!cloudSync || WiFi.status() != WL_CONNECTED || !supabaseConfigured()) {
    return false;
  }

  String rpcPath = "/rest/v1/rpc/get_device_commands";
  String body = "{\"p_device_id\":\"" + jsonEscape(String(cloudUUID)) +
                "\",\"p_device_token\":\"" + jsonEscape(String(cloudToken)) +
                "\",\"p_limit\":5}";

  WiFiClientSecure client;
  configureSupabaseTLS(client);
  HTTPClient https;

  if (!supabaseHttpBegin(https, client, rpcPath.c_str())) {
    lastCommandHttpCode = -1;
    lastCommandError = "HTTPS begin failed for get_device_commands.";
    return false;
  }

  https.addHeader("Content-Type", "application/json");
  https.addHeader("Accept", "application/json");
  addSupabaseAuthHeaders(https);

  int code = https.POST(body);
  lastCommandHttpCode = code;
  lastCloudHttpCode = code;

  if (code < 200 || code >= 300) {
    lastCommandError = supabaseErrorBody(https);
    https.end();
    return false;
  }

  String payload = https.getString();
  https.end();
  cloudCommandSuccesses++;

  int pos = 0;
  while (true) {
    int idPos = payload.indexOf("\"id\":", pos);
    if (idPos < 0) break;

    int objectStart = payload.lastIndexOf('{', idPos);
    if (objectStart < 0) break;

    // Find the closing brace while respecting quoted strings.
    int p = objectStart;
    int depth = 0;
    bool inString = false;
    bool esc = false;
    int objectEnd = -1;

    for (; p < (int)payload.length(); p++) {
      char c = payload[p];

      if (inString) {
        if (esc) {
          esc = false;
        } else if (c == '\\') {
          esc = true;
        } else if (c == '"') {
          inString = false;
        }
        continue;
      }

      if (c == '"') {
        inString = true;
      } else if (c == '{') {
        depth++;
      } else if (c == '}') {
        depth--;
        if (depth == 0) {
          objectEnd = p;
          break;
        }
      }
    }

    if (objectEnd < 0) break;

    String obj = payload.substring(objectStart, objectEnd + 1);
    String id = extractJsonStringField(obj, "id");
    String cmd = extractJsonStringField(obj, "command");
    String cmdPayload = extractJsonObjectField(obj, "payload");

    if (id.length() == 0 || cmd.length() == 0) {
      pos = objectEnd + 1;
      continue;
    }

    if (id == lastExecutedCommandId) {
      acknowledgeDeviceCommand(id, "already_executed");
      pos = objectEnd + 1;
      continue;
    }

    String result;
    bool ok = executeCloudCommand(cmd, cmdPayload, result);

    lastCloudCommand = cmd + " " + cmdPayload;
    lastCloudCommandResult = ok ? result : String("ERROR: ") + result;
    lastCloudCommandAt = millis();
    lastCloudPayload = obj;
    lastCloudRxAt = millis();

    if (ok) {
      lastCommandError = "";
      lastExecutedCommandId = id;
    } else {
      lastCommandError = lastCloudCommandResult;
    }

    bool ackOk = acknowledgeDeviceCommand(
      id,
      ok ? result : String("ERROR: ") + result
    );

    if (!ackOk && lastCommandError.length() == 0) {
      lastCommandError = "Command executed locally, but cloud ACK failed.";
    }

    if (cmd.equalsIgnoreCase("reboot") && ok) {
      // Never reboot until the cloud has successfully acknowledged the command.
      // Otherwise an ACK failure leaves the command pending and can create an
      // automatic reboot loop (often observed as a rapidly blinking LED).
      if (ackOk) {
        rebootAfterAck = true;
      } else {
        lastCommandError = "Reboot command was not acknowledged; restart cancelled to prevent a reboot loop.";
      }
    }

    pos = objectEnd + 1;
  }

  if (rebootAfterAck) {
    rebootAfterAck = false;
    vTaskDelay(pdMS_TO_TICKS(500));
    ESP.restart();
  }

  return true;
}


// ---- display smoothing for the live millivolt readout ---------------------
//
// The live loop deliberately uses the 200 ms window so the dashboard updates
// continuously rather than in visible steps. That window's honest noise floor
// is about 2 %, measured on this board: 22 consecutive readings of one 10 k
// reference ran 151.5 to 161.6 mV. Nothing is faulty -- that IS the 200 ms
// figure, and it is exactly the wander an operator sees while calibrating.
//
// So the acquisition stays fast and only the displayed number is filtered.
// The raw value is still what gets logged and uploaded; smoothing a stored
// measurement would be falsifying it.
static float displaySmooth(uint8_t idx, uint8_t ch, float raw) {
  if (idx >= MAX_PLANTS || ch >= DISPLAY_CHANNELS) return 0.0f;
  if (!isfinite(raw) || raw <= 0.0f) return dispValue[idx][ch];

  dispRing[idx][ch][dispHead[idx][ch]] = raw;
  dispHead[idx][ch] = (uint8_t)((dispHead[idx][ch] + 1) % VPP_DISPLAY_TAPS);
  if (dispCount[idx][ch] < VPP_DISPLAY_TAPS) dispCount[idx][ch]++;

  // Median first, so a single outlier cannot move the readout at all; then the
  // EMA so what remains drifts smoothly instead of stepping. A median alone
  // still steps; an EMA alone still passes outliers through, attenuated.
  const uint8_t n = dispCount[idx][ch];
  float tmp[VPP_DISPLAY_TAPS];
  for (uint8_t i = 0; i < n; ++i) tmp[i] = dispRing[idx][ch][i];
  sortFloatArray(tmp, n);
  const float med = medianFloat(tmp, n);

  // Snap rather than crawl when the value genuinely moves. Without this the
  // slow alpha would take seconds to follow a probe being moved to another
  // plant, and look like a fault.
  float& cur = dispValue[idx][ch];
  if (cur <= 0.0f || fabsf(med - cur) > 0.25f * cur) { cur = med; return cur; }

  cur += DISPLAY_EMA_ALPHA * (med - cur);
  return cur;
}

// Is something actually wired to this channel?
//
// The excitation reaches the probe through R_REF, so the probe terminal is the
// bottom leg of a divider. With nothing connected there is no current path and
// the terminal rides up to the excitation itself, which the calibration curve
// resolves as an impedance above its ceiling. That over-range reading is the
// open-circuit signature, and it is why this asks the curve rather than
// comparing raw millivolts: the curve already knows this channel's gain.
// Three-valued on purpose. Returning "absent" when the channel has no
// calibration made a newly wired node UNDETECTABLE: this test asks the
// channel's own model, a fresh channel has no model, so it reported absent
// forever -- and the auto-drop below then undid any manual /save_nodes three
// cycles later. Detection needed a model; fitting a model needed the node
// active. Wiring 33 k to GPIO 10 on 12 Sep hit exactly this.
//
// An uncalibrated channel now yields NODE_PRESENCE_UNKNOWN, which neither
// adds nor drops it. Manual configuration sticks until there is a model
// to judge by, which is what lets a new channel be calibrated at all.
#define NODE_PRESENCE_ABSENT   0
#define NODE_PRESENCE_PRESENT  1
#define NODE_PRESENCE_UNKNOWN  2

static uint8_t nodeProbeLooksConnected(uint8_t idx) {
  float noiseMv = 0.0f, qualityPct = 0.0f;
  const float vpp = measurePrecisionVpp(idx, noiseMv, qualityPct);
  if (!isfinite(vpp) || vpp <= 0.0f) return NODE_PRESENCE_ABSENT;

  const float r = precisionModelPredictR(idx, vpp);
  if (!isfinite(r) || r <= 0.0f) {
    // No usable model. Say so rather than guessing: a raw-millivolt threshold
    // would need this channel's gain, which is precisely what is missing.
    return precisionCalibrationReady(idx) ? NODE_PRESENCE_ABSENT
                                          : NODE_PRESENCE_UNKNOWN;
  }

  // Allow half a decade above the audited ceiling before calling it open: a
  // dry or freshly inserted probe reads high before it settles, and retiring a
  // real plant is worse than briefly missing a new one.
  const float ceiling = (precisionResolvableMaxOhm[idx] > 0.0f)
                        ? precisionResolvableMaxOhm[idx] * 1.5f
                        : 150000.0f;
  return (r < ceiling) ? NODE_PRESENCE_PRESENT : NODE_PRESENCE_ABSENT;
}

// Debounced in both directions. One open reading -- a sweep throwaway, a
// nudged probe, a hand brushing the pot -- must not add or drop a node.
static void applyNodePresence(uint8_t idx, uint8_t presence) {
  // No opinion: leave the streaks and the node count exactly as they are.
  if (presence == NODE_PRESENCE_UNKNOWN) return;
  const bool here = (presence == NODE_PRESENCE_PRESENT);
  if (here) {
    nodeAbsentStreak[idx] = 0;
    if (nodePresentStreak[idx] < 255) nodePresentStreak[idx]++;
  } else {
    nodePresentStreak[idx] = 0;
    if (nodeAbsentStreak[idx] < 255) nodeAbsentStreak[idx]++;
  }

  if (here && idx == numActivePlants && numActivePlants < MAX_PLANTS &&
      nodePresentStreak[idx] >= NODE_DETECT_CONFIRMATIONS) {
    numActivePlants = (uint8_t)(idx + 1);
    nodePresentStreak[idx] = 0;
    // The dashboard already polls the node count, so a new channel shows up
    // there on its own within one refresh.
  } else if (!here && (uint8_t)(idx + 1) == numActivePlants && numActivePlants > 1 &&
             nodeAbsentStreak[idx] >= NODE_DETECT_CONFIRMATIONS) {
    numActivePlants = idx;
    if (activePlantIndex >= numActivePlants) activePlantIndex = 0;
    nodeAbsentStreak[idx] = 0;
  }
}

void hardwareMeasurementTask(void* parameter) {
  (void)parameter;

  for (;;) {
    if (!adsConnected || numActivePlants == 0) {
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }

    // Dispersion sweep.
    //
    // The five-frequency sweep costs about 2 s, so it does not belong in the
    // per-reading path -- but R, C and the dispersion ratio change over hours,
    // not seconds, so once every DISPERSION_INTERVAL_MS per node is ample.
    {
      static uint32_t lastSweepMs[MAX_PLANTS] = {};
      const uint8_t sn = activePlantIndex;
      if (sn < MAX_PLANTS && adsConnected && !hwYieldRequested &&
          (lastSweepMs[sn] == 0 || millis() - lastSweepMs[sn] >= (uint32_t)cfgSweepMinutes * 60000UL)) {
        lastSweepMs[sn] = millis();
        if (hwAcquire(3000)) {
          precisionCalibrationInProgress = true;
          SweepPoint sw[SWEEP_FREQ_COUNT];
          hwMarkChannelDisturbed(sn);
          runDispersionSweep(sn, sw);
          if (fixtureSolved[sn]) extractTissueRC(sn, sw, SWEEP_FREQ_COUNT);
          computeLayerProfile(sn, sw, SWEEP_FREQ_COUNT);
          // Publish the extraction. Without this the sweep computed R and C
          // into tissue*[] and then dropped them: nothing copied them into the
          // channel the dashboard and the cloud actually read, which is the
          // second reason membrane capacitance has always shown as null.
          if (measurementMutex &&
              xSemaphoreTake(measurementMutex, pdMS_TO_TICKS(MEASUREMENT_SNAPSHOT_WAIT_MS)) == pdTRUE) {
            PlantChannel& ps = plants[sn];
            ps.membraneCapCm_nF = (isfinite(tissueCnF[sn]) && tissueCnF[sn] > 0.0f)
                                    ? tissueCnF[sn] : 0.0f;
            ps.phaseAngleDeg    = isfinite(tissuePhaseDeg[sn]) ? tissuePhaseDeg[sn] : 0.0f;
            // Ratio of the lowest to the highest sweep frequency impedance.
            // In healthy tissue the membranes shunt as frequency rises, so
            // low/high > 1; as membranes break down the ratio falls toward 1.
            ps.dispersionRatio = (isfinite(dispersionLowZ[sn]) && dispersionLowZ[sn] > 0.0f &&
                                  isfinite(dispersionHighZ[sn]) && dispersionHighZ[sn] > 0.0f)
                                   ? (dispersionLowZ[sn] / dispersionHighZ[sn]) : 0.0f;
            xSemaphoreGive(measurementMutex);
          }
          precisionCalibrationInProgress = false;
          lastDrivenChannel = 0xFF;
          driftMarkDisturbed();
          hwRelease();
        }
      }
    }

    // Node detection. Alternate between the first unused channel (has a probe
    // just been plugged in?) and the last active one (has one been pulled?),
    // so neither direction starves the other.
    {
      if (adsConnected && !hwYieldRequested && !precisionCalibrationInProgress &&
          millis() - lastNodeDetectMs >= NODE_DETECT_INTERVAL_MS) {
        lastNodeDetectMs = millis();
        nodeDetectCheckAbsent = !nodeDetectCheckAbsent;
        const uint8_t probeIdx = (nodeDetectCheckAbsent && numActivePlants > 1)
                                 ? (uint8_t)(numActivePlants - 1)
                                 : numActivePlants;
        if (probeIdx < MAX_PLANTS && plantGpioIsSafe(plants[probeIdx].gpio)) {
          if (hwAcquire(3000)) {
            precisionCalibrationInProgress = true;
            const uint8_t here = nodeProbeLooksConnected(probeIdx);
            precisionCalibrationInProgress = false;
            lastDrivenChannel = 0xFF;
            hwRelease();
            applyNodePresence(probeIdx, here);
          }
        }
      }
    }

    // Stand aside if a web handler is waiting for the hardware.
    if (hwYieldRequested) {
      vTaskDelay(pdMS_TO_TICKS(120));
      continue;
    }

    // Take only the HARDWARE lock for the acquisition. Readers are no longer
    // blocked behind it -- see the note on hwMutex.
    if (hwMutex && xSemaphoreTake(hwMutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    if (precisionCalibrationInProgress) {
      if (hwMutex) xSemaphoreGive(hwMutex);
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }

    const uint8_t plantIdx = activePlantIndex;
    const uint32_t started = millis();

    // Let the 10 uF coupling capacitor reach its DC operating point on this
    // channel before sampling. Without this the reading depends on how
    // recently the channel was switched rather than on the tissue.
    if (plantIdx != lastDrivenChannel) {
      enablePlantDriveFreq(plantIdx, cfgDriveHz);
      // Interruptible: 650 ms is long enough that a web handler waiting on the
      // hardware would otherwise time out behind it. Abandoning the cycle here
      // costs one reading; making the operator retry a signal check costs the
      // bring-up session.
      if (hwSleepInterruptible(PRECISION_CHANNEL_SETTLE_MS)) {
        disableAllDrives();
        lastDrivenChannel = 0xFF;
        dwellCount = 0;          // the channel was abandoned mid-settle
        if (hwMutex) xSemaphoreGive(hwMutex);
        vTaskDelay(pdMS_TO_TICKS(40));
        continue;
      }
      lastDrivenChannel = plantIdx;
      // A channel change is a disturbance too: the coupling network has just
      // been re-energised, so the first readings on it must not steer the gain.
      driftMarkDisturbed();
    }

    // Second checkpoint: the acquisition below runs ~350 ms with no further
    // opportunity to stand aside.
    if (hwYieldRequested) {
      disableAllDrives();
      lastDrivenChannel = 0xFF;
      dwellCount = 0;
      if (hwMutex) xSemaphoreGive(hwMutex);
      vTaskDelay(pdMS_TO_TICKS(40));
      continue;
    }

    // Auto-zero: capture the amplifier's own offset and noise floor with the
    // excitation OFF, immediately before the driven measurement. Subtracting
    // it removes AD620/LM358 offset drift and any standing common-mode
    // residue, which is the difference between a reading that is repeatable
    // over an afternoon and one that wanders with temperature.
    const float offsetMv = measureOffsetBaseline(plantIdx);

    float noiseMv = 0.0f;
    float qualityPct = 0.0f;
    float measuredVpp = measurePrecisionVpp(plantIdx, noiseMv, qualityPct);

    // The offset is a DC term and Vpp is a difference, so it cancels to first
    // order -- but a large residual means the front end is not sitting where
    // it should, so it is recorded rather than silently ignored.
    precisionOffsetMv[plantIdx] = offsetMv;

    if (hwMutex) xSemaphoreGive(hwMutex);

    // From here on we only touch published state, so take the short data lock.
    if (measurementMutex &&
        xSemaphoreTake(measurementMutex, pdMS_TO_TICKS(MEASUREMENT_SNAPSHOT_WAIT_MS)) != pdTRUE) {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    // Still recovering from a sweep: measure, but do not publish. Nothing
    // downstream sees this reading -- no sequence bump, so the dashboard does
    // not treat it as new, and no journal entry, upload or anomaly score.
    if (hwDiscardReadings[plantIdx] > 0) {
      hwDiscardReadings[plantIdx]--;
      if (measurementMutex) xSemaphoreGive(measurementMutex);
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    PlantChannel& p = plants[plantIdx];

    precisionMeasurementSequence[plantIdx]++;
    precisionLastMeasureMs[plantIdx] = millis();
    precisionLastMeasureWallMs[plantIdx] = millis();
    precisionLastDurationMs[plantIdx] = millis() - started;
    lastMeasurementEpoch[plantIdx] = networkTimeValid ? time(nullptr) : 0;

    p.measurementNoiseMv = noiseMv;
    p.measurementQuality = qualityPct;
    p.vpp = measuredVpp;
    p.lastVpp = measuredVpp;
    displaySmooth(plantIdx, DISP_MV, measuredVpp);

    // Instrument drift. The reference node is the ruler, so it UPDATES the
    // gain estimate; every other node is corrected BY it, back into the gain
    // regime its calibration curve was captured in. p.vpp above keeps the raw
    // millivolts, because the diagnostics have to show what was actually
    // measured, not what the correction implies.
    if (plantIdx == driftRefNode) driftObserveReference(measuredVpp, qualityPct);
    if (plantIdx == 0 && isfinite(measuredVpp) && measuredVpp > 0.0f) {
      trimRing[trimRingPos] = measuredVpp;
      trimRingPos = (uint8_t)((trimRingPos + 1) % TRIM_RING_N);
      if (trimRingCount < TRIM_RING_N) ++trimRingCount;
    }
    const float correctedVpp = driftCorrectVpp(plantIdx, measuredVpp) * trimGain;

    float measuredR = resistanceFromPrecisionVpp(plantIdx, correctedVpp);

    // Watchdog: a long run of unresolvable readings is the signature of a
    // dead excitation, and the drive cannot notice that by itself.
    driveObserveCycle(plantIdx, measuredR > 0.0f, measuredVpp);

    if (measuredR == -2.0f) {
      p.rawZ = -2.0f;
      p.filteredZ = -2.0f;
      p.isCalculating = true;
      p.stableCount = 0;
      p.anomalyScore = 0.0f;
      p.anomalyStatus = 0;
      p.dispersionRatio = 0.0f;
      p.membraneCapCm_nF = 0.0f;
      p.phaseAngleDeg = 0.0f;
      p.zSweep[0] = p.zSweep[1] = p.zSweep[2] = 0.0f;
      p.zReal[0] = p.zReal[1] = p.zReal[2] = 0.0f;
      p.zImag[0] = p.zImag[1] = p.zImag[2] = 0.0f;
    }
    else if (measuredR == -4.0f) {
      p.rawZ = -4.0f;
      p.filteredZ = -4.0f;
      p.isCalculating = false;
      p.stableCount = 0;
      p.anomalyScore = 0.0f;
      p.anomalyStatus = 0;
      p.dispersionRatio = 0.0f;
      p.membraneCapCm_nF = 0.0f;
      p.phaseAngleDeg = 0.0f;
      p.zSweep[0] = p.zSweep[1] = p.zSweep[2] = 0.0f;
      p.zReal[0] = p.zReal[1] = p.zReal[2] = 0.0f;
      p.zImag[0] = p.zImag[1] = p.zImag[2] = 0.0f;
    }
    else if (measuredR == -3.0f) {
      p.rawZ = -3.0f;
      p.filteredZ = -3.0f;
      p.isCalculating = false;
      p.stableCount = 0;
      p.anomalyScore = 0.0f;
      p.anomalyStatus = 0;
      p.dispersionRatio = 0.0f;
      p.membraneCapCm_nF = 0.0f;
      p.phaseAngleDeg = 0.0f;
      p.zSweep[0] = p.zSweep[1] = p.zSweep[2] = 0.0f;
      p.zReal[0] = p.zReal[1] = p.zReal[2] = 0.0f;
      p.zImag[0] = p.zImag[1] = p.zImag[2] = 0.0f;
    }
    else if (measuredR <= 0.0f || measuredVpp < PRECISION_MIN_VPP_MV) {
      p.rawZ = -1.0f;
      p.filteredZ = -1.0f;
      p.isCalculating = false;
      p.stableCount = 0;
      p.anomalyScore = 0.0f;
      p.anomalyStatus = 0;
      p.dispersionRatio = 0.0f;
      p.membraneCapCm_nF = 0.0f;
      p.phaseAngleDeg = 0.0f;
      p.zSweep[0] = p.zSweep[1] = p.zSweep[2] = 0.0f;
      p.zReal[0] = p.zReal[1] = p.zReal[2] = 0.0f;
      p.zImag[0] = p.zImag[1] = p.zImag[2] = 0.0f;
    }
    else {
      p.rawZ = measuredR;

      bool exactAnchor = false;
      float anchorErrorPct = NAN;
      const int anchorIdx = precisionFindBestAnchor(plantIdx, measuredVpp, &anchorErrorPct);
      if (anchorIdx >= 0) {
        // Quantising to the anchor is fine -- it is the best estimate we have
        // when the reading sits inside a reference's tolerance. Throwing the
        // median history away is not. Measured on a 10 k reference, readings
        // straddled the anchor band about half the time, so this reset fired
        // every other reading and the filter never accumulated any history:
        // filtered ohms scattered 3.2 % while the raw millivolts they came
        // from scattered only 1.96 %. The filter was making the number worse.
        measuredR = precisionOhms[anchorIdx];
        exactAnchor = true;
      }

      // Seed on the first reading only. Previously an anchor match also took
      // this branch, which skipped the median and the EMA entirely -- so the
      // displayed value jumped between a snapped anchor and an unfiltered
      // interpolation with nothing damping the transition.
      if (p.filteredZ <= 0.0f) {
        p.filteredZ = measuredR;
      }
      else {
        const float relativeChange =
          fabsf(measuredR - p.filteredZ) / max(p.filteredZ, 1.0f);

        if (relativeChange >= (PRECISION_FAST_CHANGE_PERCENT / 100.0f)) {
          precisionResetRHistory(plantIdx);
          p.filteredZ = measuredR;
        }
        else {
          const float medianR = precisionHistoryMedian(plantIdx, measuredR);
          const float oldLog = log10f(max(p.filteredZ, 1.0f));
          const float newLog = log10f(max(medianR, 1.0f));
          p.filteredZ = powf(10.0f,
            oldLog + PRECISION_FILTER_ALPHA * (newLog - oldLog));
        }
      }

      // Ohms is the number an operator actually reads, so it gets the same
      // display filter as the millivolts. Measured at 2.42 % sd unsmoothed --
      // worse than the 1.80 % raw millivolts it is derived from, because the
      // anchor quantisation steps between exact reference values.
      displaySmooth(plantIdx, DISP_Z, p.filteredZ);

      p.isCalculating = false;
      p.zSweep[0] = p.filteredZ;
      p.zSweep[1] = 0.0f;
      p.zSweep[2] = 0.0f;
      p.zReal[0] = p.filteredZ;
      p.zReal[1] = 0.0f;
      p.zReal[2] = 0.0f;
      p.zImag[0] = 0.0f;
      p.zImag[1] = 0.0f;
      p.zImag[2] = 0.0f;
      p.dispersionRatio = 0.0f;
      p.membraneCapCm_nF = 0.0f;
      p.phaseAngleDeg = 0.0f;
      // --- accuracy engine -------------------------------------------
      // Uncertainty first: it depends on the resolve method recorded by
      // resistanceFromPrecisionVpp() during this same call.
      precisionComputeSigma(plantIdx, measuredVpp, noiseMv, p.filteredZ);

      // Temperature-normalised value. Identical to filteredZ while no sensor
      // is fitted; never a fabricated correction.
      precisionZComp25[plantIdx] = temperatureCompensate(p.filteredZ);

      // Electrode/contact drift against the slow baseline.
      updateElectrodeDrift(plantIdx, p.filteredZ, qualityPct);

      // Per-plant baseline, stress score and diurnal recovery window.
      // The compensated value rides alongside so the diurnal window can say
      // how much of the rhythm survives temperature normalisation. It is NAN
      // when no sensor is fitted, which keeps the corrected figures null
      // rather than silently equal to the raw ones.
      updatePlantTrends(plantIdx, p.filteredZ,
                        isfinite(currentTemperatureC) ? precisionZComp25[plantIdx] : NAN);
      // Score this reading against what this plant has looked like so far,
      // then read the direction of travel. Both are cheap -- a few dozen
      // floating point operations -- so they run inline.
      mlObserve(plantIdx);
      mlDiagnose(plantIdx);

      // The anomaly score now reflects measurement trustworthiness AND
      // contact integrity, so a clean waveform read through a drying
      // electrode no longer scores as healthy.
      const float trustScore = isfinite(contactQualityPct[plantIdx])
        ? contactQualityPct[plantIdx]
        : qualityPct;

      p.anomalyScore = constrain(100.0f - trustScore, 0.0f, 100.0f);
      p.anomalyStatus = (trustScore >= 80.0f) ? 0 : ((trustScore >= 60.0f) ? 1 : 2);

      // A saturated front end is never "healthy" regardless of waveform
      // stability, because a clipped wave is stable and wrong.
      if (precisionLastSaturated[plantIdx]) {
        p.anomalyStatus = 2;
        p.anomalyScore = max(p.anomalyScore, 75.0f);
      }

      if (p.filteredZ > 0.0f) {
        localLogs[localLogHead].timestampSec = millis() / 1000UL;
        localLogs[localLogHead].plantIdx = plantIdx;
        localLogs[localLogHead].zValue = p.filteredZ;
        localLogs[localLogHead].cmValue = 0.0f;
        localLogs[localLogHead].anomalyScore = p.anomalyScore;
        localLogHead = (localLogHead + 1) % LOCAL_LOG_CAPACITY;
        if (localLogCount < LOCAL_LOG_CAPACITY) localLogCount++;
      }
    }

    // Dwell on a channel for several readings before moving on.
    //
    // Switching channels costs PRECISION_CHANNEL_SETTLE_MS (650 ms) waiting for
    // the coupling capacitor, while the acquisition itself is ~450 ms. Strict
    // round-robin therefore paid the settle on EVERY reading: ~1100 ms each.
    // Dwelling amortises one settle across PRECISION_DWELL readings:
    //
    //   round-robin   650 + 450                = 1100 ms per reading
    //   dwell of 3   (650 + 3*450) / 3         =  650 ms per reading
    //
    // That is a ~40 % faster refresh with no loss of accuracy -- the settle is
    // only needed after a channel CHANGE, not between repeats on one channel.
    // Consecutive readings on one node also make the EWMA and drift baselines
    // converge faster, which is what the live view actually shows.
    if (++dwellCount >= cfgDwell) {
      dwellCount = 0;
      activePlantIndex = (activePlantIndex + 1) % max<uint8_t>(numActivePlants, 1);
    }

    if (measurementMutex) xSemaphoreGive(measurementMutex);

    // ADS1115 A2 = soil sensor. Always restore a wide input range before the
    // 1-3 V single-ended sensor is read.
    //
    // This must hold hwMutex, not just i2cMutex. The PGA gain is a single
    // shared register: a precision burst sets it once and then reads its
    // samples in 16-conversion blocks, releasing i2cMutex between blocks. Soil
    // sampling slipping into one of those gaps rewrote the gain mid-burst and
    // silently scaled part of a /diag or calibration measurement by up to 16x.
    // hwMutex is the lock that actually means "the analog chain is mine".
    bool soilHoldsHw = false;
    bool soilHoldsI2c = false;
    if (adsConnected && !hwYieldRequested && hwAcquire(300)) {
      soilHoldsHw = true;
      soilHoldsI2c = (!i2cMutex || xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(80)) == pdTRUE);
      if (!soilHoldsI2c) { hwRelease(); soilHoldsHw = false; }
    }
    if (soilHoldsHw) {
      ads.setGain(SOIL_ADC_GAIN);

      int32_t sum = 0;
      int16_t mn = 32767;
      int16_t mx = -32768;

      for (uint8_t i = 0; i < SOIL_SAMPLE_COUNT; ++i) {
        const int16_t v = ads.readADC_SingleEnded(SOIL_ADC_CHAN);
        sum += v;
        mn = min(mn, v);
        mx = max(mx, v);
        if ((i & 1u) == 1u) taskYIELD();
      }

      const int rawAvg = (int)lroundf(
        (float)(sum - mn - mx) / (float)(SOIL_SAMPLE_COUNT - 2));

      // Is a probe actually connected?
      //
      // map() + constrain() turns a disconnected input into a confident
      // "100 % wet": a floating or grounded A2 reads near zero counts, which
      // is below soilWetRaw, so it clamps to the top of the scale. Every row
      // ever pushed carried soil_moisture = 100 for exactly this reason.
      //
      // That is not a cosmetic bug. The whole point of pairing soil moisture
      // with impedance is to separate "the field is dry" from "the plant
      // cannot drink" -- rising impedance WITH wet soil is the root-rot and
      // vascular-wilt signature. A sensor permanently stuck at "wet" would
      // make that test fire forever on healthy plants.
      //
      // A real 0-3.3 V probe sits well above 1000 counts at GAIN_ONE
      // (~0.125 V). Below that, report nothing rather than a fabricated value.
      // map() divides by (dry - wet). The calibration endpoints are operator
      // settable, so equal values are reachable and would fault here.
      // Temperature shares this window: the ADS1115 range is already ours,
      // hwMutex is held, and both are slow-moving single-ended channels.
      {
        float tC = 0.0f;
        const bool got = readTemperatureNTC(tC);
        currentNtcCandidateC = got ? tC : NAN;
        readSht41();

        // A manual temperature is an operator statement and outranks the pin.
        if (temperatureSource != "manual") {
          if (got && cfgTempSensorFitted) {
            currentTemperatureC = tC;
            temperatureSource   = "ntc_a3";
          } else {
            // Either nothing plausible on A3, or something plausible that
            // nobody has confirmed is a thermistor. Both mean: do not
            // compensate. "unconfirmed" says a number exists but is not
            // trusted, which is different from "none".
            currentTemperatureC = NAN;
            temperatureSource   = got ? "unconfirmed" : "none";
          }
        }
        ads.setGain(SOIL_ADC_GAIN);   // restore the range the soil read expects
      }

      // Detect a FLOATING input, not just a grounded one.
      //
      // The old test was rawAvg > SOIL_MIN_VALID_COUNTS, which only catches a
      // pin shorted to ground. A disconnected A2 floats somewhere mid-scale,
      // sails through, and map() then clamps it to a confident percentage --
      // this device reported 100 % soil moisture, with soil_present true, from
      // a pin that had nothing attached to it.
      //
      // That is not a cosmetic fault. Rising impedance WITH wet soil is the
      // root-rot and vascular-wilt signature, so a channel permanently pinned
      // at 100 % would arm that alarm forever on healthy plants.
      //
      // Level alone cannot separate floating from connected, but noise can: a
      // real resistive divider has an output impedance of a few kOhm and is
      // quiet, while a floating high-impedance input picks up mains hum and
      // wanders. The peak-to-peak spread across the burst is therefore the
      // discriminator. Both figures are published so the threshold can be
      // checked against a real probe rather than trusted on faith.
      const int soilSpread = (int)(mx - mn);
      const bool soilSpanOk = (soilDryRaw != soilWetRaw);
      const bool soilQuiet  = (soilSpread <= SOIL_MAX_SPREAD_COUNTS);
      const bool soilConnected = (rawAvg > SOIL_MIN_VALID_COUNTS) && soilSpanOk && soilQuiet;
      const int pct = soilConnected
        ? constrain(map(rawAvg, soilDryRaw, soilWetRaw, 0, 100), 0, 100)
        : -1;

      if (measurementMutex &&
          xSemaphoreTake(measurementMutex, pdMS_TO_TICKS(MEASUREMENT_SNAPSHOT_WAIT_MS)) == pdTRUE) {
        currentSoilPercent = pct;
        currentSoilRaw = rawAvg;
        currentSoilSpread = soilSpread;
        soilSensorPresent = soilConnected;
        xSemaphoreGive(measurementMutex);
      }

      if (i2cMutex) xSemaphoreGive(i2cMutex);
      hwRelease();
    }

    vTaskDelay(pdMS_TO_TICKS(25));
  }
}


void cloudWorkerTask(void* parameter) {
  (void)parameter;
  uint32_t lastPushRun = 0;
  uint32_t lastCommandRun = 0;
  for (;;) {
    const uint32_t now = millis();
    // The main loop serves the web page, the console and the measurement
    // watchdog. On 19 Nov 2026 it stopped for about a day while this task kept
    // heart-beating, so the device looked alive and recorded nothing until the
    // reset button. Ten minutes without a loop pass is never normal.
    if (loopAliveMs != 0 && (now - loopAliveMs) > LOOP_STALL_RESTART_MS) {
      Serial.println(F("[watchdog] main loop stalled for 10 min; restarting"));
      if (nvsLock(200)) {
        prefs.begin("plantae_sys", false);
        prefs.putString("rst_why", "loop_stall");
        prefs.end();
        nvsUnlock();
      }
      delay(80);
      ESP.restart();
    }
    if (cloudSync && WiFi.status() == WL_CONNECTED && supabaseConfigured() && networkTimeValid) {
      if (now - lastCommandRun >= CLOUD_COMMAND_INTERVAL_MS) {
        lastCommandRun = now;
        if (!cloudMutex || xSemaphoreTake(cloudMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          if (!networkMutex || xSemaphoreTake(networkMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            cloudHttpBusy = true;
            pollDeviceCommandsFromSupabase();
            cloudHttpBusy = false;
            if (networkMutex) xSemaphoreGive(networkMutex);
          }
          if (cloudMutex) xSemaphoreGive(cloudMutex);
        }
      }
      if (now - lastPushRun >= cloudPushIntervalMs) {
        lastPushRun = now;
        if (!cloudMutex || xSemaphoreTake(cloudMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          if (!networkMutex || xSemaphoreTake(networkMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            cloudHttpBusy = true;
            pushTelemetryToSupabase();
            cloudHttpBusy = false;
            if (networkMutex) xSemaphoreGive(networkMutex);
          }
          if (cloudMutex) xSemaphoreGive(cloudMutex);
        }
      }

      // Drain the offline backlog first. This is what makes the device usable
      // in the field: everything recorded without a network is handed over the
      // moment one appears, oldest first, and the watermark only advances on a
      // confirmed write so an interrupted upload re-sends rather than loses.
      // journalPendingRecords() opens and stats a LittleFS file. At the 50 ms
      // loop period that was 20 flash lookups a second forever; the backlog
      // cannot change fast enough to justify it.
      static uint32_t lastBacklogCheck = 0;
      const bool backlogDue = (lastBacklogCheck == 0) || (now - lastBacklogCheck >= 2000UL);
      if (backlogDue) lastBacklogCheck = now;

      if (backlogDue && journalPendingRecords() > 0) {
        if (!cloudMutex || xSemaphoreTake(cloudMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          if (!networkMutex || xSemaphoreTake(networkMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            cloudHttpBusy = true;
            // A few batches per pass so a long backlog clears in minutes, but
            // bounded so heartbeat and live push still get a turn.
            for (uint8_t b = 0; b < 4 && journalPendingRecords() > 0; ++b) {
              if (!journalUploadBatch()) break;
            }
            cloudHttpBusy = false;
            if (networkMutex) xSemaphoreGive(networkMutex);
          }
          if (cloudMutex) xSemaphoreGive(cloudMutex);
        }
      }

      // Labelled observations are small and rare, so one per pass keeps them
      // moving without ever competing with the telemetry backlog.
      if (observationsPending() > 0) {
        if (!cloudMutex || xSemaphoreTake(cloudMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          if (!networkMutex || xSemaphoreTake(networkMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            cloudHttpBusy = true;
            uploadOneObservation();
            cloudHttpBusy = false;
            if (networkMutex) xSemaphoreGive(networkMutex);
          }
          if (cloudMutex) xSemaphoreGive(cloudMutex);
        }
      }

      // Liveness. Runs regardless of whether telemetry is flowing.
      if (now - lastHeartbeatAt >= HEARTBEAT_INTERVAL_MS) {
        lastHeartbeatAt = now;   // stamp first so a failure cannot busy-loop
        if (!cloudMutex || xSemaphoreTake(cloudMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          if (!networkMutex || xSemaphoreTake(networkMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            cloudHttpBusy = true;
            sendDeviceHeartbeat();
            cloudHttpBusy = false;
            if (networkMutex) xSemaphoreGive(networkMutex);
          }
          if (cloudMutex) xSemaphoreGive(cloudMutex);
        }
      }

      // Calibration backup: on request, and once an hour as a safety net.
      const bool calDue =
        calibrationUploadRequested ||
        (lastCalibrationUploadAt == 0 && now > 60000UL) ||
        (lastCalibrationUploadAt != 0 && now - lastCalibrationUploadAt >= 3600000UL);

      if (calDue) {
        if (!cloudMutex || xSemaphoreTake(cloudMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          if (!networkMutex || xSemaphoreTake(networkMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            cloudHttpBusy = true;
            const bool ok = pushCalibrationToSupabase();
            cloudHttpBusy = false;
            // Clear the request flag only on success, so a failed upload is
            // retried rather than silently dropped.
            //
            // Stamp the clock on BOTH paths here rather than relying on
            // pushCalibrationToSupabase() to do it on success. The first arm of
            // calDue is (lastCalibrationUploadAt == 0 && uptime > 60 s); any
            // future success path that forgets the stamp would leave that arm
            // true and re-POST the whole calibration table every 50 ms.
            if (ok) calibrationUploadRequested = false;
            lastCalibrationUploadAt = now;
            if (networkMutex) xSemaphoreGive(networkMutex);
          }
          if (cloudMutex) xSemaphoreGive(cloudMutex);
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}


// =====================================================================
// SERIAL BENCH CONSOLE
//
// Line-oriented diagnostics on the USB port. This exists because the most
// important question about an analog front end -- "does it give the same
// answer twice?" -- cannot be answered by looking at one reading in a web
// page. It needs N runs and a standard deviation, printed somewhere you can
// read while your hands are on the probes.
//
//   help            list commands
//   rep [n] [hz]    repeat a measurement n times and report the spread
//   sweep           measure every frequency in SWEEP_FREQS_HZ
//   fix <ohms>      capture the instrument response using a known resistor
//   rc              sweep, then extract tissue R and C
//   fixclr          forget the stored instrument response
// =====================================================================

static String consoleLine;

static void consolePrintSweep(const SweepPoint* sw, uint8_t n) {
  Serial.println(F("  Hz    Vpp(mV)   phase   sigma   resid   50Hz    60Hz    |Z|(ohm)"));
  Serial.println(F("  ----  --------  ------  ------  ------  ------  ------  --------"));
  for (uint8_t i = 0; i < n; ++i) {
    const SweepPoint& p = sw[i];
    char line[128];
    if (!p.ok) {
      snprintf(line, sizeof(line), "  %-4lu  (no result)", (unsigned long)p.freqHz);
    } else {
      char z[16];
      if (p.zOhm > 0.0f) snprintf(z, sizeof(z), "%8.1f", p.zOhm);
      else               snprintf(z, sizeof(z), "       -");
      snprintf(line, sizeof(line),
        "  %-4lu  %8.3f  %6.1f  %6.4f  %6.3f  %6.3f  %6.3f  %s",
        (unsigned long)p.freqHz, p.vppMv, p.phaseDeg, p.sigmaMv,
        p.residMv, p.mains50Mv, p.mains60Mv, z);
    }
    Serial.println(line);
  }
}

// What 'fix' has stored. 'curve' used to print only the precision table, so a
// fixture holding four references read as "(nothing captured yet)".
static void consolePrintFixture() {
  Serial.println(F("\nfixture references ('fix'), node 0"));
  const uint8_t n = fixPtCount[0];
  if (!n) { Serial.println(F("  (none stored)")); return; }
  Serial.print(F("  reference     "));
  for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i)
    Serial.printf("  %5lu Hz", (unsigned long)SWEEP_FREQS_HZ[i]);
  Serial.println(F("   order"));
  for (uint8_t j = 0; j < n; ++j) {
    Serial.printf("  %-14s", ohmLabel(fixPtOhms[0][j]).c_str());
    for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i)
      Serial.printf("  %8.2f", fixPtVpp[0][j][i]);
    const bool ok = (j == 0) || (fixPtVpp[0][j][0] > fixPtVpp[0][j-1][0]);
    Serial.println(ok ? F("   ok") : F("   NOT ABOVE THE ONE BEFORE"));
  }
  if (n < 2) Serial.println(F("  at least two are needed before readings convert to ohms"));
}

// The acquisition task did not hand the hardware over inside the wait.
static void consoleBusy() {
  Serial.println(F("hardware busy -- the measurement task did not release it in time."));
  Serial.println(F("Nothing was measured or stored. Send the command again in a few seconds."));
}

static void consoleExec(String cmd) {
  cmd.trim();
  if (cmd.length() == 0) return;

  String verb = cmd;
  String rest = "";
  const int sp = cmd.indexOf(' ');
  if (sp > 0) { verb = cmd.substring(0, sp); rest = cmd.substring(sp + 1); rest.trim(); }
  verb.toLowerCase();

  if (verb == "help" || verb == "?") {
    Serial.println(F("\nPlantae bench console"));
    Serial.println(F("  rep [n] [hz]  repeat a measurement and report the spread"));
    Serial.println(F("  sweep         measure every excitation frequency"));
    Serial.println(F("  fix <ohms>    store a known resistor as a reference; repeat for each one"));
    Serial.println(F("                (takes over a minute, and needs two before ohms resolve)"));
    Serial.println(F("  rc            sweep, then extract tissue R and C"));
    Serial.println(F("  fixclr        forget every stored reference"));
    Serial.println(F("  ml            feature table, novelty score and diagnosis"));
    Serial.println(F("  acc           integration window vs repeatability"));
    Serial.println(F("  win <ms>      set the integration window"));
    Serial.println(F("  raw [hz]      full detail behind one measurement"));
    Serial.println(F("  curve         stored references and calibration, and which are usable"));
    Serial.println(F("  layers        outer/middle/inner tissue profile"));
    Serial.println(F("  status        is the ADC answering, and the DC level on each input"));
    return;
  }

  // "0.0000 mV, sigma 0" from rep looks like a measurement and is not one: it
  // is what an ADC that never answered produces, and nothing on this console
  // could tell that apart from a dead signal path. This asks the two questions
  // that separate them -- is the converter on the bus, and what DC level is on
  // each of its inputs.
  if (verb == "status") {
    if (!hwAcquire(15000)) { consoleBusy(); return; }
    const bool heldI2c = (!i2cMutex || xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(500)) == pdTRUE);
    if (!heldI2c) { hwRelease(); consoleBusy(); return; }

    Wire.beginTransmission(0x48);
    const uint8_t ack = Wire.endTransmission();
    Serial.printf("\nADS1115 at 0x48 (SDA %d, SCL %d): %s\n", I2C_SDA_PIN, I2C_SCL_PIN,
                  ack == 0 ? "answering" : "NOT ANSWERING");
    Serial.printf("found at boot: %s\n", adsConnected ? "yes" : "NO -- measurements are skipped until it is, reset after fixing");

    if (ack == 0) {
      ads.setGain(GAIN_ONE);                       // +/-4.096 V full scale
      static const char* const what[4] = {
        "AD620 output, expect about 2.5 V",
        "mid-rail reference, expect about 2.5 V",
        "soil probe",
        "temperature divider" };
      for (uint8_t ch = 0; ch < 4; ++ch) {
        (void)ads.readADC_SingleEnded(ch);         // first one after a mux change is stale
        int16_t mn = 32767, mx = -32768; int32_t sum = 0;
        for (uint8_t i = 0; i < 16; ++i) {
          const int16_t v = ads.readADC_SingleEnded(ch);
          sum += v; if (v < mn) mn = v; if (v > mx) mx = v;
        }
        Serial.printf("  A%u  %7.4f V   swing %6.1f mV   (%s)\n", ch,
                      (sum / 16.0f) * 0.000125f, (mx - mn) * 0.125f, what[ch]);
      }
    } else {
      Serial.println(F("  check the ADS1115's VDD, GND, SDA and SCL wires, and ADDR to GND"));
    }

    // Which pin the excitation leaves on is configuration, not a constant: a
    // node saved from the portal can move it. A wire on the documented pin is
    // on the wrong pin if this says otherwise.
    Serial.printf("drive: GPIO %u (node %u of %u), %s wave, generator %s (sine code %u)\n",
                  (unsigned)plants[activePlantIndex].gpio, (unsigned)activePlantIndex + 1,
                  (unsigned)numActivePlants, cfgWaveSine ? "sine" : "square",
                  driveAttachOk ? "started" : "DID NOT START", (unsigned)sineFail);

    if (i2cMutex) xSemaphoreGive(i2cMutex);
    lastDrivenChannel = 0xFF;
    driftMarkDisturbed();
    hwRelease();
    return;
  }

  if (verb == "fixclr") {
    fixPtCount[0] = 0;
    solveFixture(0);
    saveFixture(0);
    Serial.println(F("instrument response cleared"));
    return;
  }

  if (!adsConnected) { Serial.println(F("ADS1115 not detected")); return; }

  if (verb == "rep") {
    int n = 10;
    uint32_t hz = cfgDriveHz;
    if (rest.length()) {
      const int sp2 = rest.indexOf(' ');
      if (sp2 > 0) { n = rest.substring(0, sp2).toInt(); hz = (uint32_t)rest.substring(sp2 + 1).toInt(); }
      else n = rest.toInt();
    }
    n  = constrain(n, 2, 40);
    if (hz == 0) hz = cfgDriveHz;

    if (!hwAcquire(15000)) { consoleBusy(); return; }
    precisionCalibrationInProgress = true;

    Serial.printf("\nrepeatability: %d runs at %lu Hz\n", n, (unsigned long)hz);
    double s = 0, s2 = 0;
    float lo = 1e30f, hi = -1e30f;
    double residSum = 0, m50 = 0, m60 = 0;
    int okN = 0;
    for (int i = 0; i < n; ++i) {
      CoherentMeasurement m;
      if (!measureCoherent(0, hz, m)) { Serial.printf("  %2d  FAILED\n", i + 1); continue; }
      Serial.printf("  %2d  %9.4f mV   phase %7.2f   sigma %7.4f   resid %6.3f   n=%u\n",
                    i + 1, m.vppMv, m.phaseDeg, m.sigmaMv, m.residMv, (unsigned)m.n);
      s += m.vppMv; s2 += (double)m.vppMv * m.vppMv;
      lo = min(lo, m.vppMv); hi = max(hi, m.vppMv);
      residSum += m.residMv; m50 += m.mains50Mv; m60 += m.mains60Mv;
      ++okN;
      vTaskDelay(pdMS_TO_TICKS(30));
    }
    precisionCalibrationInProgress = false;
    lastDrivenChannel = 0xFF;
    driftMarkDisturbed();
    hwRelease();

    if (okN >= 2) {
      const double mean = s / okN;
      const double var  = max(0.0, s2 / okN - mean * mean);
      const double sd   = sqrt(var * okN / (okN - 1));
      Serial.printf("\n  mean      %10.4f mV\n", mean);
      Serial.printf("  std dev   %10.4f mV   (%.3f %% of mean)\n", sd, 100.0 * sd / max(mean, 1e-9));
      Serial.printf("  spread    %10.4f mV   (%.3f %% peak-to-peak)\n", hi - lo,
                    100.0 * (hi - lo) / max(mean, 1e-9));
      Serial.printf("  resid avg %10.4f mV\n", residSum / okN);
      Serial.printf("  mains 50  %10.4f mV      60 Hz %8.4f mV\n", m50 / okN, m60 / okN);
    }
    return;
  }

  if (verb == "sweep" || verb == "rc") {
    if (!hwAcquire(20000)) { consoleBusy(); return; }
    precisionCalibrationInProgress = true;
    SweepPoint sw[SWEEP_FREQ_COUNT];
    hwMarkChannelDisturbed(0);   /* recovery after this sweep is not publishable */
    const uint8_t got = runDispersionSweep(0, sw);
    precisionCalibrationInProgress = false;
    lastDrivenChannel = 0xFF;
    driftMarkDisturbed();
    hwRelease();

    Serial.printf("\nsweep: %u of %u frequencies returned a result\n",
                  (unsigned)got, (unsigned)SWEEP_FREQ_COUNT);
    consolePrintSweep(sw, SWEEP_FREQ_COUNT);

    if (verb == "rc") {
      if (!fixtureSolved[0]) {
        Serial.println(F("\nno instrument response stored -- run 'fix <ohms>' with a known resistor first"));
        return;
      }
      computeLayerProfile(0, sw, SWEEP_FREQ_COUNT);
      if (!extractTissueRC(0, sw, SWEEP_FREQ_COUNT)) {
        Serial.println(F("\nextraction failed: need at least 3 frequencies with a resolvable |Z|"));
        return;
      }
      Serial.println();
      Serial.printf("  tissue R        %10.1f ohm\n", tissueR[0]);
      Serial.printf("  C (magnitude)   %10.3f nF\n", tissueCnF[0]);
      if (isfinite(tissueCnFPhase[0]))
        Serial.printf("  C (phase)       %10.3f nF\n", tissueCnFPhase[0]);
      if (isfinite(tissueAgreePct[0]))
        Serial.printf("  agreement       %10.1f %% apart\n", tissueAgreePct[0]);
      Serial.printf("  fit R2          %10.4f\n", tissueFitR2[0]);
    }
    return;
  }

  if (verb == "layers") {
    if (!fixtureSolved[0]) {
      Serial.println(F("no instrument response stored -- run 'fix <ohms>' first,"));
      Serial.println(F("otherwise |Z| cannot be separated from the fixture's own rolloff"));
      return;
    }
    if (!hwAcquire(25000)) { consoleBusy(); return; }
    precisionCalibrationInProgress = true;
    SweepPoint sw[SWEEP_FREQ_COUNT];
    hwMarkChannelDisturbed(0);   /* recovery after this sweep is not publishable */
    runDispersionSweep(0, sw);
    computeLayerProfile(0, sw, SWEEP_FREQ_COUNT);
    extractTissueRC(0, sw, SWEEP_FREQ_COUNT);
    precisionCalibrationInProgress = false;
    lastDrivenChannel = 0xFF;
    driftMarkDisturbed();
    hwRelease();

    Serial.println();
    Serial.println(F("tissue layer profile, node 0"));
    Serial.println(F("  Low frequency cannot cross cell membranes, so the current"));
    Serial.println(F("  detours around the cells. Higher frequency starts to get in."));
    Serial.println();
    char l[132];
    snprintf(l, sizeof(l), "  outer  (apoplast, %lu Hz)   %10.1f ohm",
             (unsigned long)SWEEP_FREQS_HZ[0], layerOuterOhm[0]);
    Serial.println(l);
    snprintf(l, sizeof(l), "  middle (membrane, %lu Hz)   %10.1f ohm",
             (unsigned long)cfgDriveHz, layerMiddleOhm[0]);
    Serial.println(l);
    snprintf(l, sizeof(l), "  inner  (symplast, %lu Hz)   %10.1f ohm",
             (unsigned long)SWEEP_FREQS_HZ[SWEEP_FREQ_COUNT-1], layerInnerOhm[0]);
    Serial.println(l);
    Serial.println();
    snprintf(l, sizeof(l), "  outer/inner ratio      %10.3f", layerRatio[0]);
    Serial.println(l);
    snprintf(l, sizeof(l), "  penetration            %9.1f %%", layerPenetrationPct[0]);
    Serial.println(l);
    Serial.print(F("  reading: "));
    Serial.println(layerVerdict(0));
    Serial.println();
    Serial.println(F("  NOTE 30-200 Hz is the bottom of the beta dispersion. This is a"));
    Serial.println(F("  real relative indicator, not a Cole-Cole R0/Rinf separation."));
    return;
  }

  if (verb == "curve") {
    consolePrintFixture();
    precisionAuditCurve(0);
    Serial.println();
    Serial.println(F("stored calibration, node 0"));
    Serial.println(F("  reference        Vpp(mV)    used   note"));
    Serial.println(F("  --------------   --------   ----   ----------------------------"));
    uint8_t shown = 0;
    for (uint8_t i = 0; i < PRECISION_POINTS; ++i) {
      if (!(precisionVppMv[0][i] >= PRECISION_MIN_VPP_MV)) continue;
      ++shown;
      char l[128];
      snprintf(l, sizeof(l), "  %-14s   %8.4f   %-4s   %s",
               ohmLabel(precisionOhms[i]).c_str(),
               precisionVppMv[0][i],
               precisionPointUsable[0][i] ? "yes" : "NO",
               precisionPointUsable[0][i] ? "" : "voltage not consistent with resistance");
      Serial.println(l);
    }
    if (!shown) { Serial.println(F("  (nothing captured yet)")); return; }
    Serial.println();
    Serial.print(F("  usable points   ")); Serial.println(precisionUsableCount[0]);
    Serial.print(F("  resolvable range "));
    if (precisionUsableCount[0] >= 2) {
      Serial.print(ohmLabel(precisionResolvableMinOhm[0]));
      Serial.print(F("  to  "));
      Serial.println(ohmLabel(precisionResolvableMaxOhm[0]));
      Serial.println(F("  Readings outside that range cannot be trusted; capture more"));
      Serial.println(F("  references inside it, or accept that the front end stops there."));
    } else {
      Serial.println(F("(need at least two consistent points)"));
    }
    return;
  }

  if (verb == "raw") {
    // Everything behind one measurement, so a suspicious calibration point can
    // be explained instead of guessed at. The gain index and the clipping flag
    // are the two that matter most: a range chosen badly produces a plausible
    // but constant amplitude, which is what a flat region in the calibration
    // curve actually looks like from the outside.
    uint32_t hz = rest.length() ? (uint32_t)rest.toInt() : cfgDriveHz;
    if (hz == 0) hz = cfgDriveHz;

    if (!hwAcquire(15000)) { consoleBusy(); return; }
    precisionCalibrationInProgress = true;
    PreciseWindow _pw;

    CoherentMeasurement m;
    const bool ok = measureCoherent(0, hz, m);

    precisionCalibrationInProgress = false;
    lastDrivenChannel = 0xFF;
    driftMarkDisturbed();
    hwRelease();

    if (!ok) { Serial.println(F("measurement failed")); return; }

    const float lsb = precisionMvPerCount(m.gainIdx);
    const float fsMv = precisionGainMaxMv(m.gainIdx);
    Serial.println();
    Serial.print(F("drive           ")); Serial.print(m.actualHz, 4); Serial.println(F(" Hz"));
    Serial.print(F("samples         ")); Serial.print(m.n);
    Serial.print(F(" over ")); Serial.print(m.windowUs / 1000.0f, 1);
    Serial.print(F(" ms  =  ")); Serial.print(m.sampleHz, 1); Serial.println(F(" SPS"));
    Serial.print(F("PGA index       ")); Serial.print(m.gainIdx);
    Serial.print(F("  (full scale +/-")); Serial.print(fsMv, 1);
    Serial.print(F(" mV, LSB ")); Serial.print(lsb, 6); Serial.println(F(" mV)"));
    Serial.print(F("clipping        "));
    Serial.println(precisionLastSaturated[0] ? F("YES -- range is wrong, reading is invalid")
                                             : F("no"));
    Serial.print(F("harmonics fitted")); Serial.print(F("  ")); Serial.println(m.harmonics);
    Serial.print(F("fundamental     ")); Serial.print(m.ampMv, 4); Serial.println(F(" mV amplitude"));
    Serial.print(F("reported Vpp    ")); Serial.print(m.vppMv, 4); Serial.println(F(" mV"));
    Serial.print(F("DC level        ")); Serial.print(m.dcMv, 4); Serial.println(F(" mV"));
    Serial.print(F("phase           ")); Serial.print(m.phaseDeg, 2); Serial.println(F(" deg"));
    Serial.print(F("THD             ")); Serial.print(m.thdPct, 1); Serial.println(F(" %"));
    Serial.print(F("residual        ")); Serial.print(m.residMv, 4); Serial.println(F(" mV"));
    Serial.print(F("sigma           ")); Serial.print(m.sigmaMv, 4); Serial.println(F(" mV"));
    Serial.print(F("mains 50 / 60   ")); Serial.print(m.mains50Mv, 3);
    Serial.print(F(" / ")); Serial.print(m.mains60Mv, 3); Serial.println(F(" mV"));

    // Raw span, so under- and over-range are both visible at a glance.
    int16_t lo = 32767, hi = -32768;
    for (uint16_t i = 0; i < m.n; ++i) { lo = min(lo, cohRaw[i]); hi = max(hi, cohRaw[i]); }
    Serial.print(F("raw counts      ")); Serial.print(lo); Serial.print(F(" .. ")); Serial.print(hi);
    Serial.print(F("  span ")); Serial.print((long)hi - (long)lo);
    Serial.print(F("  = ")); Serial.print(100.0f * ((long)hi - (long)lo) / 65536.0f, 1);
    Serial.println(F(" % of range"));
    if ((long)hi - (long)lo < 2000)
      Serial.println(F("  NOTE: span is small; the PGA could step up for more resolution"));
    return;
  }

  if (verb == "acc") {
    // Integration time vs repeatability, measured rather than assumed.
    //
    // Two effects pull in opposite directions. A longer window narrows the
    // lock-in's noise bandwidth (1/T), so random noise should fall as
    // 1/sqrt(T). But a longer window also exposes slow drift -- thermal,
    // electrode, contact -- which GROWS with time. The best window is wherever
    // those two curves cross, and that is a property of this hardware in this
    // room, not something to look up in a datasheet.
    const uint32_t wins[] = { 100, 200, 300, 500, 800, 1200 };
    const uint8_t nw = sizeof(wins) / sizeof(wins[0]);
    const int reps = 8;
    const uint32_t saved = cohWindowMs;

    if (!hwAcquire(60000)) { consoleBusy(); return; }
    precisionCalibrationInProgress = true;

    Serial.println();
    Serial.print(F("accuracy matrix at "));
    Serial.print((unsigned long)cfgDriveHz);
    Serial.print(F(" Hz, "));
    Serial.print(reps);
    Serial.println(F(" runs per window"));
    Serial.println(F("  window   mean(mV)     SD(mV)    SD(%)   spread(%)   resid    n"));
    Serial.println(F("  ------   ---------   -------   ------   ---------   ------   ---"));

    for (uint8_t wi = 0; wi < nw; ++wi) {
      cohWindowMs = wins[wi];
      double s1 = 0, s2 = 0, rs = 0;
      float lo = 1e30f, hi = -1e30f;
      int ok = 0;
      uint16_t nn = 0;
      for (int r = 0; r < reps; ++r) {
        CoherentMeasurement m;
        if (!measureCoherent(0, PRECISION_TEST_FREQ_HZ, m)) continue;
        s1 += m.vppMv;
        s2 += (double)m.vppMv * m.vppMv;
        rs += m.residMv;
        lo = min(lo, m.vppMv);
        hi = max(hi, m.vppMv);
        nn = m.n;
        ++ok;
        vTaskDelay(pdMS_TO_TICKS(20));
      }
      char l[144];
      if (ok >= 2) {
        const double mean = s1 / ok;
        const double sd = sqrt(max(0.0, (s2 / ok - mean * mean)) * ok / (ok - 1));
        snprintf(l, sizeof(l),
                 "  %5lu   %9.3f   %7.4f   %6.3f   %9.3f   %6.2f   %3u",
                 (unsigned long)wins[wi], mean, sd, 100.0 * sd / mean,
                 100.0 * (hi - lo) / mean, rs / ok, (unsigned)nn);
      } else {
        snprintf(l, sizeof(l), "  %5lu   (failed)", (unsigned long)wins[wi]);
      }
      Serial.println(l);
    }

    cohWindowMs = saved;
    precisionCalibrationInProgress = false;
    lastDrivenChannel = 0xFF;
    driftMarkDisturbed();
    hwRelease();
    Serial.println();
    Serial.print(F("window restored to "));
    Serial.print((unsigned long)cohWindowMs);
    Serial.println(F(" ms"));
    return;
  }

  if (verb == "win") {
    const long v = rest.toInt();
    if (v >= 50 && v <= 3000) {
      cohWindowMs = (uint32_t)v;
      Serial.print(F("window = "));
      Serial.print((unsigned long)cohWindowMs);
      Serial.println(F(" ms"));
    } else {
      Serial.print(F("window is "));
      Serial.print((unsigned long)cohWindowMs);
      Serial.println(F(" ms (usage: win <50..3000>)"));
    }
    return;
  }

  if (verb == "ml") {
    Serial.printf("\nnode 0 -- learned from %lu readings (need %d)\n",
                  (unsigned long)mlSamples[0], ML_MIN_LEARN);
    Serial.println(F("  feature      value      mean       sd         z"));
    Serial.println(F("  -----------  ---------  ---------  ---------  ------"));
    for (uint8_t i = 0; i < FEAT_COUNT; ++i) {
      const FeatureStats& st = featStats[0][i];
      const float sd = mlSigma(st);
      char l[128];
      if (!featValid[0][i]) {
        snprintf(l, sizeof(l), "  %-11s  (not available this cycle)", FEATURE_NAMES[i]);
      } else if (!isfinite(sd)) {
        snprintf(l, sizeof(l), "  %-11s  %9.4f  %9.4f  %9s  %6s",
                 FEATURE_NAMES[i], featLast[0][i], st.mean, "-", "-");
      } else {
        snprintf(l, sizeof(l), "  %-11s  %9.4f  %9.4f  %9.4f  %6.2f",
                 FEATURE_NAMES[i], featLast[0][i], st.mean, sd,
                 (featLast[0][i] - st.mean) / sd);
      }
      Serial.println(l);
    }
    Serial.printf("\n  novelty   %s  (over %u features)\n",
                  isfinite(noveltyScore[0]) ? String(noveltyScore[0], 3).c_str() : "-",
                  (unsigned)noveltyCount[0]);
    Serial.printf("  diagnosis %s  (%.0f %%)\n", dxName(plantDx[0]), plantDxConf[0]);
    Serial.println(dxExplain(plantDx[0]));
    return;
  }


  if (verb == "fix") {
    const float ohms = rest.toFloat();
    if (!(ohms > 0.0f)) { Serial.println(F("usage: fix <ohms>   e.g.  fix 10000")); return; }
    if (fixPtCount[0] >= FIXTURE_MAX_POINTS) {
      Serial.println(F("fixture table full -- run 'fixclr' first")); return;
    }
    if (!hwAcquire(25000)) { consoleBusy(); return; }
    // Said before the sweep, not after: the silence reads as a hang, and a
    // second 'fix' sent into it used to run as soon as the first finished.
    Serial.printf("measuring %.0f ohm at %u frequencies -- over a minute, do not send it again\n",
                  (double)ohms, (unsigned)SWEEP_FREQ_COUNT);
    Serial.flush();
    precisionCalibrationInProgress = true;
    SweepPoint sw[SWEEP_FREQ_COUNT];
    hwMarkChannelDisturbed(0);   /* recovery after this sweep is not publishable */
    const uint8_t got = runDispersionSweep(0, sw);
    precisionCalibrationInProgress = false;
    lastDrivenChannel = 0xFF;
    driftMarkDisturbed();
    hwRelease();
    // Anything typed during the sweep was typed at an instrument that looked
    // stuck. Drop it rather than act on it.
    while (Serial.available()) (void)Serial.read();

    if (got < SWEEP_FREQ_COUNT) {
      Serial.printf("only %u of %u frequencies measured; reference NOT stored\n",
                    (unsigned)got, (unsigned)SWEEP_FREQ_COUNT);
      return;
    }
    float vv[SWEEP_FREQ_COUNT], pp[SWEEP_FREQ_COUNT];
    for (uint8_t i = 0; i < SWEEP_FREQ_COUNT; ++i) { vv[i] = sw[i].vppMv; pp[i] = sw[i].phaseDeg; }
    const float clash = fixtureOrderConflict(0, ohms, vv);
    if (clash > 0.0f) {
      Serial.printf("NOT stored. %.0f ohm read %.2f mV, on the wrong side of the stored %.0f ohm\n",
                    (double)ohms, (double)vv[0], (double)clash);
      Serial.println(F("reference: a larger resistor must read higher. Check the resistor value"));
      Serial.println(F("and the wiring. If the stored one is the bad capture, run 'fixclr'."));
      consolePrintFixture();
      return;
    }
    if (!fixtureAddPoint(0, ohms, vv, pp)) {
      Serial.println(F("could not store the reference")); return;
    }
    saveFixture(0);

    Serial.printf("stored %.0f ohm. fixture now holds %u reference(s)", (double)ohms,
                  (unsigned)fixPtCount[0]);
    if (fixtureSolved[0])
      Serial.printf(", span %.0f..%.0f ohm\n",
                    (double)fixPtOhms[0][0], (double)fixPtOhms[0][fixPtCount[0]-1]);
    else
      Serial.println(F(" -- at least two are needed"));
    return;
  }

  Serial.printf("unknown command '%s' -- try 'help'\n", verb.c_str());
}

static void serviceSerialConsole() {
  while (Serial.available()) {
    const char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') { consoleExec(consoleLine); consoleLine = ""; continue; }
    if (consoleLine.length() < 96) consoleLine += c;
  }
}

void setup() {
  Serial.begin(115200);
  bootResetReason = esp_reset_reason();
  bootResetReasonText = resetReasonToString(bootResetReason);
  delay(100);
  cloudMutex = xSemaphoreCreateMutex();
  networkMutex = xSemaphoreCreateMutex();
  measurementMutex = xSemaphoreCreateMutex();
  i2cMutex = xSemaphoreCreateMutex();
  nvsMutex = xSemaphoreCreateMutex();
  hwMutex = xSemaphoreCreateMutex();
  journalMutex = xSemaphoreCreateMutex();

  loadSupabaseApiKey();

  WiFi.persistent(false);
  WiFi.setSleep(false);
  WiFi.mode(WIFI_AP_STA);
  WiFi.setAutoReconnect(true);
  loadOrCreateAdminPin();
  Serial.print(F("[security] device PIN ")); Serial.print(adminPin);
  Serial.print(F("  access point password ")); Serial.println(apPassword);
  WiFi.softAP(AP_SSID, apPassword.c_str());

  captiveDns.setErrorReplyCode(DNSReplyCode::NoError);
  captiveDns.setTTL(30);
  captiveDnsUp = captiveDns.start(53, "*", WiFi.softAPIP());

  initializeDeviceIdentity();

  if (!LittleFS.begin(false)) {
    LittleFS.begin(true);
  }
  if (!LittleFS.exists("/plantae_log.csv")) {
    File f = LittleFS.open("/plantae_log.csv", FILE_WRITE);
    if (f) {
      f.println("Uptime_Sec,Probe_Index,Plant_Thirst_Ohm,Sigma_Pct,Resolve_Method,Soil_Wetness_Pct,Quality_Pct,Contact_Pct,Electrode_Drift_Pct,Anomaly_Score");
      f.close();
    }
  }

  // Load Parameters
  if (nvsLock()) {
    prefs.begin("plantae_sys", true);
    flashLogIntervalMs = prefs.getULong("flash_int", 10000);
    cloudPushIntervalMs = prefs.getULong("push_int", 10000UL);
    // One-time move off the old 2 s default stored in NVS (20 Nov 2026).
    if (!prefs.getBool("push_v2", false)) {
      if (cloudPushIntervalMs < 10000UL) cloudPushIntervalMs = 10000UL;
      prefs.putULong("push_int", cloudPushIntervalMs);
      prefs.putBool("push_v2", true);
    }
    ewmaAlpha = prefs.getFloat("alpha", 0.15f);
    soilDryRaw = prefs.getInt("soil_dry", 18500);
    soilWetRaw = prefs.getInt("soil_wet", 8200);
    String sSsid = prefs.getString("sta_ssid", "");
    String sPass = prefs.getString("sta_pass", "");
    cloudSync    = prefs.getBool("c_sync", true);
    sSsid.toCharArray(staSsid, sizeof(staSsid));
    sPass.toCharArray(staPassword, sizeof(staPassword));
    prefs.end();
    nvsUnlock();
  }

  // Restore the saved node set BEFORE calibration, so per-node curves are
  // loaded against the correct active-node count.
  // Size the journal against the filesystem that actually exists, and make
  // room if a previous build filled it.
  {
    const uint32_t total = (uint32_t)LittleFS.totalBytes();
    const uint32_t used  = (uint32_t)LittleFS.usedBytes();
    if (total > 16384UL) journalSoftCap = (uint32_t)((uint64_t)total * 55ULL / 100ULL);
    if (total > 0 && used * 100ULL / total >= 90ULL) {
      // The CSV log is a convenience export and can be regenerated; the
      // journal holds telemetry that has not reached the cloud yet. So the
      // log is what gets sacrificed.
      LittleFS.remove("/plantae_log.csv");
      Serial.printf("[fs] %lu/%lu bytes used; cleared CSV log to reclaim space\n",
                    (unsigned long)used, (unsigned long)total);
    }
  }

  journalLoadState();

  loadNodeConfig();

  loadPrecisionCalibration();
  for (uint8_t n = 0; n < MAX_PLANTS; ++n) precisionAuditCurve(n);
  loadManualConfig();
  loadTrim();
  loadStatusRef();
  aiLoad();
  if (nvsLock()) {
    prefs.begin("plantae_sys", false);
    bootRestartWhy = prefs.getString("rst_why", "");
    if (bootRestartWhy.length()) prefs.remove("rst_why");
    prefs.end();
    nvsUnlock();
  }
  if (bootRestartWhy.length()) { Serial.print(F("[boot] last restart: ")); Serial.println(bootRestartWhy); }
  loadPump();
  loadDiurnalHistory();
  loadFixtures();


  if (strlen(staSsid) > 0) {
    WiFi.begin(staSsid, staPassword);
  }

  // Start NTP as soon as STA is connected; synchronization continues asynchronously.
  if (WiFi.status() == WL_CONNECTED) ensureNetworkTime();

  server.on("/", handleRoot);
  server.on("/logo", handleLogo);
  server.on("/selftest", handleSelfTest);
  server.on("/save_logo", HTTP_POST, [](){ if (!pinGateOk()) { sendPinRequired(); return; } handleSaveLogo(); });
  server.on("/data", handleData);
  server.on("/live", handleLiveData);
  server.on("/health", [](){
    server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate, max-age=0");
    // Free heap and its low-water mark matter on a device expected to run for
    // weeks: a slow leak shows up here long before it causes a crash.
    String h = "{\"ok\":true,\"uptime_ms\":" + String(millis());
    h += ",\"ads_connected\":" + String(adsConnected ? "true" : "false");
    h += ",\"wifi\":" + String(WiFi.status() == WL_CONNECTED ? "true" : "false");
    h += ",\"heap_free\":" + String((uint32_t)ESP.getFreeHeap());
    h += ",\"heap_min\":" + String((uint32_t)ESP.getMinFreeHeap());
    h += ",\"journal_pending\":" + String(journalPendingRecords());
    h += ",\"soil_present\":" + String(soilSensorPresent ? "true" : "false");
    h += "}";
    server.send(200, "application/json", h);
  });
  // Per-feature ML detail for one node. This is the view that was missing
  // when the novelty score ran to 117: only the aggregate was published, so
  // there was no way to see which feature produced it, what its learned mean
  // and sd were, or whether it had stalled.
  server.on("/ml", [](){
    int node = server.hasArg("node") ? server.arg("node").toInt() : activePlantIndex;
    if (node < 0 || node >= (int)MAX_PLANTS) node = 0;
    String j = "{\"ok\":true,\"node\":" + String(node);
    j += ",\"min_learn\":" + String(ML_MIN_LEARN);
    j += ",\"freeze_z\":" + String(ML_FREEZE_Z, 1);
    j += ",\"max_z\":" + String(ML_MAX_Z, 1);
    j += ",\"slow_lane\":" + String(ML_SLOW_LANE);
    j += ",\"samples\":" + String(mlSamples[node]);
    j += ",\"novelty\":" + noveltyJson((uint8_t)node);
    j += ",\"diagnosis\":\"" + String(dxName(plantDx[node])) + "\"";
    j += ",\"worst\":";
    {
      const char* w = mlWorstFeatureName((uint8_t)node);
      if (w) { j += "\""; j += w; j += "\""; } else { j += "null"; }
    }
    j += ",\"worst_z\":";
    {
      const float z = mlWorstZOf((uint8_t)node);
      j += isfinite(z) ? String(z, 3) : String("null");
    }
    j += ",\"phase_rejected\":" + String(tissuePhaseRejected[node]);
    j += ",\"phase_last_rejected_deg\":";
    j += isfinite(tissuePhaseLastRejected[node])
           ? String(tissuePhaseLastRejected[node], 2) : String("null");
    j += ",\"phase_max_deg\":" + String(TISSUE_PHASE_MAX_DEG, 0);
    j += ",\"features\":" + mlFeaturesJson((uint8_t)node);
    j += "}";
    server.send(200, "application/json", j);
  });
  server.on("/get_nodes", handleGetNodes);
  server.on("/save_nodes", HTTP_POST, [](){ if (!pinGateOk()) { sendPinRequired(); return; } handleSaveNodes(); });
  server.on("/get_settings", handleGetSettings);
  server.on("/save_settings", HTTP_POST, [](){ if (!pinGateOk()) { sendPinRequired(); return; } handleSaveSettings(); });
  server.on("/config", [](){ if ((server.method() != HTTP_GET || server.args() > 0) && !pinGateOk()) { sendPinRequired(); return; } handleConfig(); });
  server.on("/drift_baseline", [](){ if (!pinGateOk()) { sendPinRequired(); return; } handleDriftBaseline(); });
  server.on("/fixture_capture", [](){ if (!pinGateOk()) { sendPinRequired(); return; } handleFixtureCapture(); });
  server.on("/fixture_status", handleFixtureStatus);
  server.on("/fixture_export", handleFixtureExport);
  server.on("/trim", [](){ if ((server.method() != HTTP_GET || server.args() > 0) && !pinGateOk()) { sendPinRequired(); return; } handleTrim(); });
  server.on("/plant_ref", [](){ if ((server.method() != HTTP_GET || server.args() > 0) && !pinGateOk()) { sendPinRequired(); return; } handlePlantRef(); });
  server.on("/pump", [](){ if ((server.method() != HTTP_GET || server.args() > 0) && !pinGateOk()) { sendPinRequired(); return; } handlePump(); });
  server.on("/soil_check", [](){ if ((server.method() != HTTP_GET || server.args() > 0) && !pinGateOk()) { sendPinRequired(); return; } handleSoilCheck(); });
  server.on("/fixture_restore", HTTP_POST, [](){ if (!pinGateOk()) { sendPinRequired(); return; } handleFixtureRestore(); });
  server.on("/sweep_now", [](){ if (!pinGateOk()) { sendPinRequired(); return; } handleSweepNow(); });
  server.on("/observe", [](){ if ((server.method() != HTTP_GET || server.args() > 0) && !pinGateOk()) { sendPinRequired(); return; } handleObserve(); });
  server.on("/get_precision_cal", handleGetPrecisionCal);
  server.on("/capture_precision_cal", HTTP_POST, [](){ if (!pinGateOk()) { sendPinRequired(); return; } handleCapturePrecisionCal(); });
  server.on("/clear_precision_cal", HTTP_POST, [](){ if (!pinGateOk()) { sendPinRequired(); return; } handleClearPrecisionCal(); });
  server.on("/download_log", handleDownloadFlashLog);
  server.on("/clear_flash_log", HTTP_POST, [](){ if (!pinGateOk()) { sendPinRequired(); return; } handleClearFlashLog(); });
  server.on("/wifi_status", handleWiFiStatus);
  server.on("/wifi_scan", handleWiFiScan);
  server.on("/wifi_connect", HTTP_POST, [](){ if (!pinGateOk()) { sendPinRequired(); return; } handleWiFiConnect(); });
  server.on("/cloud_pull", [](){ if (!pinGateOk()) { sendPinRequired(); return; } handleCloudPull(); });
  // Front-end signal check. Measures with the excitation OFF and then ON and
  // reports both. If the two are the same, the drive is not reaching the
  // amplifier and no amount of calibration will help -- this is the single
  // most useful measurement when bringing up or repairing the analog board.
  server.on("/diag", [](){
    sendLocalApiHeaders();
    int node = server.hasArg("node") ? server.arg("node").toInt() : 0;
    if (node < 0 || node >= MAX_PLANTS) node = 0;

    if (!adsConnected) {
      server.send(503, "application/json", "{\"ok\":false,\"error\":\"ADS1115 not detected\"}");
      return;
    }
    if (!hwAcquire(3000)) {
      String e = "{\"ok\":false,\"error\":\"the acquisition task did not release the hardware within 6 s";
      e += " (waiters ";  e += String((int)hwWaiters);
      e += ", held ";     e += String(hwHeldSinceMs ? (millis() - hwHeldSinceMs) : 0UL);
      e += " ms). This is a firmware fault, not a wiring fault.\"}";
      server.send(503, "application/json", e);
      return;
    }
    const uint32_t diagWaitMs = hwLastAcquireWaitMs;
    PreciseWindow _pw;   // the signal check should show the best the board can do
    precisionCalibrationInProgress = true;

    const float offMv = measureOffsetBaseline((uint8_t)node);

    enablePlantDriveFreq((uint8_t)node, PRECISION_TEST_FREQ_HZ);
    delay(PRECISION_CHANNEL_SETTLE_MS);
    float n1 = 0.0f, q1 = 0.0f;
    const float onMv = measurePrecisionVpp((uint8_t)node, n1, q1);

    disableAllDrives();
    precisionCalibrationInProgress = false;
    lastDrivenChannel = 0xFF;
    driftMarkDisturbed();
    hwRelease();

    const float delta = onMv - fabsf(isfinite(offMv) ? offMv : 0.0f);
    const bool responds = isfinite(onMv) && onMv > 5.0f;

    String j = "{\"ok\":true,\"node\":" + String(node);
    j += ",\"wait_ms\":" + String(diagWaitMs);
    j += ",\"offset_mv\":"; j += isfinite(offMv) ? String(offMv, 4) : String("null");
    j += ",\"driven_vpp_mv\":"; j += isfinite(onMv) ? String(onMv, 4) : String("null");
    j += ",\"delta_mv\":"; j += isfinite(delta) ? String(delta, 4) : String("null");
    j += ",\"noise_mv\":" + String(n1, 4);
    j += ",\"noise_ratio_pct\":" + String((onMv > 0.001f ? n1 / onMv : 9.99f) * 100.0f, 1);
    j += ",\"quality_pct\":" + String(q1, 1);
    j += ",\"gain_index\":" + String(precisionGainIndex[node]);
    j += ",\"saturated\":"; j += precisionLastSaturated[node] ? "true" : "false";
    j += ",\"responds\":"; j += responds ? "true" : "false";
    // How close is the quiescent output to the rail for this PGA range? An
    // instrumentation amp with a proper bias return sits near its reference
    // when undriven; one whose inputs are floating charges toward a rail from
    // input bias current alone. That distinction picks out the fault.
    const float fs = precisionGainMaxMv(precisionGainIndex[node]);
    const float offPct = (fs > 0.0f && isfinite(offMv)) ? (fabsf(offMv) / fs) * 100.0f : 0.0f;
    j += ",\"offset_pct_fs\":" + String(offPct, 1);
    j += ",\"full_scale_mv\":" + String(fs, 1);
    j += ",\"drive_ok\":"; j += driveAttachOk ? "true" : "false";
    // drive_ok means "ledcAttach() succeeded", i.e. the generator was
    // CONFIGURED. It said true throughout the day the excitation was dead.
    // These three say what actually came back, so the two can never be
    // confused again. drive_output_ok is a floor test for "any output at
    // all" -- it cannot tell a weak drive from a low load, which is why the
    // measured millivolts are published beside it rather than hidden.
    // drive_observed separates "no output" from "nobody could look".
    // Before a channel is calibrated there is no witness, and reporting
    // that absence as drive_output_ok:false is the same conflation that
    // hid the 95-minute telemetry outage.
    j += ",\"drive_observed\":"; j += driveObservedVpp ? "true" : "false";
    j += ",\"drive_output_ok\":";
    j += (driveObservedVpp && isfinite(driveLastVppMv) &&
          driveLastVppMv >= DRIVE_MIN_OUTPUT_VPP_MV) ? "true" : "false";
    j += ",\"drive_last_vpp_mv\":" + String(isfinite(driveLastVppMv) ? driveLastVppMv : 0.0f, 2);
    j += ",\"drive_reattachments\":" + String(driveReattachCount);
    j += ",\"drive_reject_streak\":" + String(driveRejectStreak);
    j += ",\"drive_res_bits\":" + String((int)driveResolutionBits);
    j += ",\"drive_freq_hz\":" + String(PRECISION_TEST_FREQ_HZ);

    j += ",\"verdict\":\"";
    // Ordered by which fault masks which. A drive that never started makes
    // every downstream reading meaningless, so it is tested first.
    if (!driveAttachOk)
      j += "The excitation generator did not start. The LEDC peripheral rejected " +
           String(PRECISION_TEST_FREQ_HZ) + " Hz at the requested duty resolution, so there is no "
           "square wave on the drive pin and nothing downstream can be measured. This is a "
           "firmware fault, not a wiring fault.";
    else if (offPct > 25.0f)
      j += "Amplifier output sits at " + String(offMv, 1) + " mV with the excitation OFF -- " +
           String(offPct, 0) + "% of the +/-" + String(fs, 0) + " mV range. With no signal applied "
           "it should rest near the mid-rail reference, so the output is effectively railed "
           "before any measurement begins. This is the signature of FLOATING INPUTS: fit the "
           "330k bias resistor from EACH AD620 input (pins 2 and 3) to AGND, and make sure pin 5 "
           "(REF) is driven by the buffered mid-rail rather than left open. Until the quiescent "
           "output sits near zero, no excitation change can be measured.";
    else if (!responds)
      j += "Excitation is not reaching the amplifier. Check Rref from the drive pin to Probe A, "
           "the 330k bias resistor on EACH AD620 input to AGND, and that pin 5 (REF) is on the "
           "buffered mid-rail.";
    else if (n1 / max(onMv, 0.001f) > PRECISION_MAX_NOISE_RATIO)
      j += "Signal present but too noisy to calibrate. Shorten and twist the probe leads and keep "
           "the reference resistor still.";
    else
      j += "Front end looks healthy. Calibration should succeed.";
    j += "\"}";
    server.send(200, "application/json", j);
  });

  server.on("/journal", [](){
    sendLocalApiHeaders();
    const uint32_t sz = journalSize();
    const uint32_t pend = journalPendingRecords();
    String j = "{\"ok\":true";
    j += ",\"bytes\":" + String(sz);
    j += ",\"capacity_bytes\":" + String(journalSoftCap);
    j += ",\"fill_pct\":" + String(sz * 100.0f / (float)max<uint32_t>(journalSoftCap,1), 1);
    j += ",\"records_total\":" + String(sz / JOURNAL_REC_BYTES);
    j += ",\"records_pending\":" + String(pend);
    j += ",\"records_dropped\":" + String(journalDropped);
    j += ",\"observations_pending\":" + String(observationsPending());
    j += ",\"sent_offset\":" + String(journalSentOffset);
    j += ",\"online\":" + String(WiFi.status() == WL_CONNECTED ? "true" : "false");
    j += ",\"cloud_configured\":" + String(supabaseConfigured() ? "true" : "false");
    j += "}";
    server.send(200, "application/json", j);
  });
  server.onNotFound(handleCaptiveOrNotFound);
  {
    static const char* hdrs[] = { "X-Plantae-Pin" };
    server.collectHeaders(hdrs, 1);
  }
  server.begin();


  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  Wire.setTimeOut(50);
  Wire.setClock(400000);

  if (ads.begin(0x48)) {
    ads.setGain(GAIN_ONE);
    ads.setDataRate(RATE_ADS1115_860SPS);

    adsConnected = true;
  } else {
    adsConnected = false;
  }

  for (uint8_t i = 0; i < MAX_PLANTS; i++) {
    pinMode(plants[i].gpio, INPUT);
  }

  xTaskCreatePinnedToCore(
    hardwareMeasurementTask,
    "plantae_measure",
    MEASURE_TASK_STACK_BYTES,
    nullptr,
    1,
    &measurementTaskHandle,
    1
  );

  ArduinoOTA.setHostname("Plantae-Hub");
  ArduinoOTA.setPassword(adminPin.c_str());
  ArduinoOTA.begin();

  xTaskCreatePinnedToCore(
    cloudWorkerTask,
    "plantae_cloud",
    CLOUD_TASK_STACK_BYTES,
    nullptr,
    1,
    &cloudWorkerHandle,
    0
  );
}

void loop() {
  loopAliveMs = millis();
  if (captiveDnsUp) captiveDns.processNextRequest();
  server.handleClient();
  ArduinoOTA.handle();
  serviceSerialConsole();
  maintainWiFiConnection();
  ensureNetworkTime();
  pumpService();


  // Periodic sensor acquisition is performed by the dedicated hardware task.
  // This loop stays responsive for the local web server, buttons and OTA.

  // Software watchdog on the measurement task.
  //
  // A field unit may sit unattended for weeks. If the acquisition task ever
  // wedges -- an I2C bus lockup is the realistic case -- the web server would
  // keep answering happily while recording nothing, which is the worst kind of
  // failure: silent. Watch the sequence counter instead of trusting liveness.
  {
    static uint32_t lastSeqSeen = 0;
    static uint32_t lastSeqChange = 0;
    uint32_t seqSum = hwHandoffCount;
    for (uint8_t i = 0; i < MAX_PLANTS; ++i) seqSum += precisionMeasurementSequence[i];
    if (seqSum != lastSeqSeen) { lastSeqSeen = seqSum; lastSeqChange = millis(); }
    else if (adsConnected && lastSeqChange != 0 &&
             (millis() - lastSeqChange) > MEASURE_STALL_TIMEOUT_MS) {
      Serial.println(F("[watchdog] measurement task stalled; restarting"));
      delay(80);
      ESP.restart();
    }
    if (lastSeqChange == 0) lastSeqChange = millis();
  }

  // Flush a closed diurnal day. Done here rather than inside the measurement
  // task so an NVS write can never sit in the acquisition path.
  if (diurnalHistoryDirty) saveDiurnalHistory();

  if (millis() - lastFlashLogTime >= flashLogIntervalMs) {
    lastFlashLogTime = millis();

    // Journal EVERY node, not just whichever happened to be active. On a field
    // device the stored record is the deliverable, so a node must not go
    // unlogged simply because the round-robin was elsewhere at this tick.
    // Only while live uploads are not getting through. Journaling while
    // online re-sent every reading a second time (20 Nov 2026: 48,844
    // duplicates, drawn at their arrival time). Live upload counts as working
    // if one succeeded within three push intervals plus 30 s.
    const bool liveUploadsWorking = cloudSync && lastTelemetrySuccessAt != 0 &&
        (millis() - lastTelemetrySuccessAt) < (3UL * cloudPushIntervalMs + 30000UL);
    if (!liveUploadsWorking) {
      for (uint8_t jn = 0; jn < min<uint8_t>(numActivePlants, MAX_PLANTS); ++jn) {
        journalAppend(jn);
      }
    }

    uint8_t logPlant = activePlantIndex;
    float logZ = -1.0f;
    float logSigmaPct = NAN;
    const char* logMethod = "reject";
    float logQuality = 0.0f;
    float logContact = 0.0f;
    float logDrift = 0.0f;
    float logAnomaly = 0.0f;
    int logSoil = 0;
    bool logValid = false;

    if (measurementMutex && xSemaphoreTake(measurementMutex, pdMS_TO_TICKS(30)) == pdTRUE) {
      if (logPlant < numActivePlants) {
        logZ = plants[logPlant].filteredZ;
        logSigmaPct = precisionSigmaPct[logPlant];
        logMethod   = precisionResolveMethod[logPlant] ? precisionResolveMethod[logPlant] : "reject";
        logQuality  = plants[logPlant].measurementQuality;
        logContact  = contactQualityPct[logPlant];
        logDrift    = electrodeDriftPct[logPlant];
        logAnomaly = plants[logPlant].anomalyScore;
        logSoil = currentSoilPercent;
        logValid = logZ > 0.0f && !plants[logPlant].isCalculating;
      }
      xSemaphoreGive(measurementMutex);
    }

    if (logValid) {
      // Bound the export log. On a 128 kB filesystem an unbounded CSV starves
      // the journal, and the journal is the part that must not be lost.
      File probe = LittleFS.open("/plantae_log.csv", "r");
      const uint32_t logSz = probe ? (uint32_t)probe.size() : 0;
      if (probe) probe.close();
      if (logSz > CSV_LOG_MAX_BYTES) {
        LittleFS.remove("/plantae_log.csv");
        File hdr = LittleFS.open("/plantae_log.csv", FILE_WRITE);
        if (hdr) {
          hdr.println("Uptime_Sec,Probe_Index,Plant_Thirst_Ohm,Sigma_Pct,Resolve_Method,Soil_Wetness_Pct,Quality_Pct,Contact_Pct,Electrode_Drift_Pct,Anomaly_Score");
          hdr.close();
        }
      }
      File logFile = LittleFS.open("/plantae_log.csv", FILE_APPEND);
      if (logFile) {
        // The Cm and phase columns always wrote 0.00 because this firmware
        // does not measure them, which made every exported log appear to
        // contain dielectric data it never had. Replaced with the
        // uncertainty and contact figures the accuracy engine does produce.
        logFile.printf("%lu,%d,%.1f,%.2f,%s,%d,%.1f,%.1f,%.2f,%.1f\n",
                       millis() / 1000, logPlant, logZ,
                       isfinite(logSigmaPct) ? logSigmaPct : -1.0f, logMethod,
                       logSoil, logQuality, logContact, logDrift, logAnomaly);
        logFile.close();
      }
    }
  }



  // Explicitly yield so Wi-Fi/RTOS housekeeping is never starved by the
  // precision acquisition loop. This also reduces watchdog sensitivity on
  // boards whose networking stack is aggressive about task scheduling.
  vTaskDelay(pdMS_TO_TICKS(1));
}

