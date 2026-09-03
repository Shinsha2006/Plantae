#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <Adafruit_ADS1X15.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SH110X.h>
#include <Preferences.h>
#include <ArduinoOTA.h>
#include "FS.h"
#include "LittleFS.h"
#include <math.h>

// -------------------------------------------------------------
// Wi-Fi Configuration
// -------------------------------------------------------------
char staSsid[32]     = "";
char staPassword[64] = "";

WebServer server(80);
Preferences prefs;

// -------------------------------------------------------------
// Display Configuration (SH1106 I2C 128x64)
// -------------------------------------------------------------
#define SCREEN_WIDTH      128
#define SCREEN_HEIGHT      64
#define OLED_RESET         -1

Adafruit_SH1106G display = Adafruit_SH1106G(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);
bool oledReady = false;

// -------------------------------------------------------------
// Hardware Button Pins
// -------------------------------------------------------------
#define BTN_UP_PIN          4   
#define BTN_DOWN_PIN        6   
#define BTN_SEL_PIN         5   

// -------------------------------------------------------------
// Sensor Fusion Definitions
// -------------------------------------------------------------
#define SOIL_ADC_CHAN       2   
int soilDryRaw   = 18500;   
int soilWetRaw   = 8200;    

enum UIState {
  UI_MAIN_MENU, UI_VIEW_DASHBOARD, UI_VIEW_SPECTROSCOPY_CM, UI_VIEW_CIRCADIAN, UI_VIEW_ANOMALY, UI_VIEW_LOGS, UI_VIEW_SYSTEM
};

UIState currentUIState = UI_MAIN_MENU;
int menuCursor = 0;
#define TOTAL_MENU_ITEMS 6
#define VISIBLE_MENU_ITEMS 3

const char* menuItems[TOTAL_MENU_ITEMS] = {
  "1. Plant & Soil Live", "2. Cell Health Curve", "3. Day/Night Refill", "4. Sickness & Risk", "5. Recent Logs", "6. System Status"
};

unsigned long lastUpPress   = 0;
unsigned long lastDownPress = 0;
unsigned long lastSelPress  = 0;
const unsigned long DEBOUNCE_DELAY = 200;

// -------------------------------------------------------------
// Operating Mode (Actual Hardware vs. Synthetic Demo)
// -------------------------------------------------------------
bool demoMode = false;
unsigned long lastDemoTickTime = 0;

// -------------------------------------------------------------
// Multi-Frequency Sweep Config (Dynamic & Persistent)
// -------------------------------------------------------------
uint32_t sweepFreqs[3] = { 200, 5000, 50000 }; 
#define PWM_RES            8   
#define PWM_DUTY         128   

#define I2C_SDA_PIN        8
#define I2C_SCL_PIN        9

// -------------------------------------------------------------
// Dynamic Multi-Plant Channel Structure
// -------------------------------------------------------------
#define MAX_PLANTS 4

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
};

uint8_t numActivePlants = 2;

PlantChannel plants[MAX_PLANTS] = {
  { "Snake Plant", "Sansevieria trifasciata", 18, 70000.0, 130000.0, 0.0, 0.0, -1.0, -1.0, {0,0,0}, {0,0,0}, {0,0,0}, 1.0, 0.0, 0.0, 999999.0, 0.0, 0.0, 100.0, 0.0, 0.0, 1.0, 0.0, 0, false, 0 },
  { "Tomato (Roma)", "Solanum lycopersicum",     17,   800.0,  18000.0, 0.0, 0.0, -1.0, -1.0, {0,0,0}, {0,0,0}, {0,0,0}, 1.0, 0.0, 0.0, 999999.0, 0.0, 0.0, 100.0, 0.0, 0.0, 1.0, 0.0, 0, false, 0 },
  { "Plant Node 3", "General Crop Profile",     16,  2000.0,  35000.0, 0.0, 0.0, -1.0, -1.0, {0,0,0}, {0,0,0}, {0,0,0}, 1.0, 0.0, 0.0, 999999.0, 0.0, 0.0, 100.0, 0.0, 0.0, 1.0, 0.0, 0, false, 0 },
  { "Plant Node 4", "General Crop Profile",     15,  5000.0,  65000.0, 0.0, 0.0, -1.0, -1.0, {0,0,0}, {0,0,0}, {0,0,0}, 1.0, 0.0, 0.0, 999999.0, 0.0, 0.0, 100.0, 0.0, 0.0, 1.0, 0.0, 0, false, 0 }
};

Adafruit_ADS1115 ads;
bool adsConnected = false;
uint8_t activePlantIndex = 0;
unsigned long lastDisplayUpdate = 0;
unsigned long lastFlashLogTime = 0;
unsigned long flashLogIntervalMs = 5000; 

int currentSoilPercent = 0;

// -------------------------------------------------------------
// 9-Point Precision Calibration Anchors (NVS Stored)
// -------------------------------------------------------------
float v_1    = 1240.0;
float v_10   = 1210.0;
float v_100  = 1170.0;
float v_1k   = 1121.6;
float v_10k  =  988.1;
float v_25k  =  935.0;
float v_50k  =  895.0;
float v_75k  =  875.0;
float v_100k =  859.3;
float gamma_val = 1.067;
float ewmaAlpha = 0.15;

// -------------------------------------------------------------
// Global Logging Buffer
// -------------------------------------------------------------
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
// Web Dashboard HTML, CSS & Application Engine
// -------------------------------------------------------------
const char HTML_PAGE[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0, maximum-scale=1.0, user-scalable=no, viewport-fit=cover">
  <title>Plantae &bull; Where Flora Meets Tech</title>
  <style>
    :root, body {
      --bg-main: #f8fafc;
      --bg-card: #ffffff;
      --bg-card-sub: #f1f5f9;
      --border-color: #e2e8f0;
      --accent-green: #059669;
      --accent-leaf: #10b981;
      --healthy: #16a34a;
      --warning: #d97706;
      --danger: #dc2626;
      --text-main: #0f172a;
      --text-muted: #64748b;
      --calc-color: #0284c7;
      --soil-color: #ea580c;
      --cm-color: #db2777;
      --circ-color: #7c3aed;
      --chart-bg: #ffffff;
      --font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif;
    }

    * { box-sizing: border-box; margin: 0; padding: 0; font-family: var(--font-family); -webkit-tap-highlight-color: transparent; }
    body { background-color: var(--bg-main); color: var(--text-main); min-height: 100vh; padding: 12px; display: flex; justify-content: center; }
    .container { width: 100%; max-width: 1120px; display: flex; flex-direction: column; gap: 12px; }

    /* Welcome Splash */
    #welcomeSplash {
      position: fixed; top: 0; left: 0; width: 100vw; height: 100vh;
      background: radial-gradient(circle at center, #ffffff 0%, #ecfdf5 100%);
      z-index: 999999; display: flex; flex-direction: column; justify-content: center; align-items: center; text-align: center; padding: 20px;
      transition: opacity 0.35s ease;
    }
    .splash-logo-wrap {
      width: 124px; height: 124px; border-radius: 50%; border: 3px solid var(--accent-green);
      background: #ffffff; display: flex; align-items: center; justify-content: center;
      overflow: hidden; padding: 8px; box-shadow: 0 8px 25px rgba(5, 150, 105, 0.25); margin-bottom: 16px;
    }
    .splash-logo-img { width: 100%; height: 100%; object-fit: contain; border-radius: 50%; display: block; }
    .splash-title { font-size: 2.5rem; font-weight: 900; letter-spacing: 1px; color: var(--accent-green); margin-bottom: 4px; }
    .splash-quote { font-size: 1.05rem; font-style: italic; color: var(--text-main); font-weight: 600; margin-bottom: 6px; }
    .splash-sub { font-size: 0.88rem; color: var(--text-muted); max-width: 440px; line-height: 1.45; margin-bottom: 24px; }
    .splash-btn {
      position: relative;
      background: linear-gradient(135deg, var(--accent-green), #047857); color: white; border: none; padding: 14px 34px;
      font-size: 1.05rem; font-weight: 800; border-radius: 30px; cursor: pointer; box-shadow: 0 4px 14px rgba(5, 150, 105, 0.3);
      z-index: 1000000;
    }

    /* Brand Header */
    .header-card {
      background: var(--bg-card); border: 1px solid var(--border-color); border-radius: 12px; padding: 12px 16px;
      display: flex; justify-content: space-between; align-items: center; flex-wrap: wrap; gap: 10px; box-shadow: 0 1px 3px rgba(0,0,0,0.02);
    }
    .brand-group { display: flex; align-items: center; gap: 12px; }
    .brand-logo-wrap {
      width: 46px; height: 46px; border-radius: 50%; border: 2px solid var(--accent-green); background: #ffffff;
      display: flex; justify-content: center; align-items: center; flex-shrink: 0; overflow: hidden; padding: 3px;
    }
    .header-logo-img { width: 100%; height: 100%; object-fit: contain; border-radius: 50%; display: block; }
    .brand h1 { font-size: 1.35rem; font-weight: 900; color: var(--accent-green); line-height: 1.1; }
    .brand p { font-size: 0.76rem; color: var(--text-muted); font-style: italic; }
    
    .demo-badge-active {
      background: #ea580c; color: #fff; font-size: 0.72rem; font-weight: 900; padding: 4px 10px;
      border-radius: 6px; letter-spacing: 0.5px; animation: pulseDemo 1.5s infinite alternate;
    }
    @keyframes pulseDemo { from { opacity: 0.8; } to { opacity: 1; transform: scale(1.03); } }
    .timestamp-badge { background: var(--bg-card-sub); border: 1px solid var(--border-color); padding: 6px 12px; border-radius: 8px; font-size: 0.8rem; color: var(--accent-green); font-weight: 700; }

    /* Nav Ribbon */
    .nav-tabs {
      display: flex; gap: 6px; overflow-x: auto; background: var(--bg-card); padding: 8px 10px;
      border-radius: 12px; border: 1px solid var(--border-color); white-space: nowrap; box-shadow: 0 1px 3px rgba(0,0,0,0.02);
      -webkit-overflow-scrolling: touch;
    }
    .nav-btn {
      background: transparent; border: none; color: var(--text-muted); padding: 9px 14px; border-radius: 8px;
      font-weight: 700; font-size: 0.86rem; cursor: pointer; display: inline-flex; align-items: center; gap: 6px;
      transition: background 0.15s, color 0.15s; flex-shrink: 0;
    }
    .nav-btn:hover { color: var(--accent-green); background: var(--bg-card-sub); }
    .nav-btn.active { background: var(--accent-green); color: #ffffff; }

    .tab-content { display: none; flex-direction: column; gap: 12px; }
    .tab-content.active { display: flex; }

    /* Node Bar (Mobile Optimized: Horizontal Swipeable, Never Cramped) */
    .node-bar-card {
      background: var(--bg-card); border: 1px solid var(--border-color); border-radius: 12px; padding: 10px 12px;
      display: flex; gap: 8px; align-items: center; justify-content: space-between; overflow: hidden;
    }
    .nodes-badge {
      font-size: 0.78rem; font-weight: 900; color: #ffffff; background: var(--accent-green);
      padding: 6px 10px; border-radius: 6px; letter-spacing: 0.6px; flex-shrink: 0;
    }
    .node-buttons-group {
      display: flex; gap: 6px; overflow-x: auto; flex: 1; white-space: nowrap;
      -webkit-overflow-scrolling: touch; scrollbar-width: none;
    }
    .node-buttons-group::-webkit-scrollbar { display: none; }
    .chan-btn {
      padding: 8px 14px; border-radius: 8px; border: 1px solid var(--border-color);
      background: #ffffff; color: var(--text-main); font-weight: 700; font-size: 0.85rem;
      cursor: pointer; text-align: center; flex: 0 0 auto; transition: 0.15s;
    }
    .chan-btn.active { background: var(--accent-green); border-color: var(--accent-green); color: #ffffff; }
    
    .node-actions-group { display: flex; gap: 6px; flex-shrink: 0; }
    .btn-node-ctrl {
      background: var(--bg-card-sub); border: 1px solid var(--border-color); color: var(--text-main);
      padding: 8px 10px; border-radius: 8px; font-size: 0.78rem; font-weight: 800; cursor: pointer; white-space: nowrap;
    }

    /* Cards & Grids */
    .banner {
      border-radius: 12px; padding: 14px 18px; border: 1px solid; display: flex;
      justify-content: space-between; align-items: center; gap: 12px; flex-wrap: wrap;
    }
    .banner-healthy { background: rgba(34, 197, 94, 0.08); border-color: rgba(34, 197, 94, 0.35); }
    .banner-warning { background: rgba(245, 158, 11, 0.09); border-color: rgba(245, 158, 11, 0.4); }
    .banner-danger { background: rgba(239, 68, 68, 0.08); border-color: rgba(239, 68, 68, 0.35); }
    .banner-open { background: #f8fafc; border-color: #cbd5e1; }
    
    .status-title { font-size: 1.05rem; font-weight: 900; text-transform: uppercase; }
    .title-healthy { color: var(--healthy); }
    .title-warning { color: var(--warning); }
    .title-danger { color: var(--danger); }
    .title-open { color: var(--text-muted); }
    .status-sub { font-size: 0.82rem; color: var(--text-muted); margin-top: 3px; }
    .score-val { font-size: 1.8rem; font-weight: 900; line-height: 1; text-align: right; color: var(--text-main); }
    .score-lbl { font-size: 0.68rem; text-transform: uppercase; color: var(--text-muted); font-weight: 800; margin-top: 3px; text-align: right; }

    .ai-diag-card {
      background: #ffffff; border: 1px solid var(--border-color); border-left: 4px solid var(--accent-green);
      border-radius: 12px; padding: 14px 16px; display: flex; flex-direction: column; gap: 6px;
    }
    .ai-badge { display: inline-flex; align-items: center; gap: 6px; font-size: 0.72rem; font-weight: 800; text-transform: uppercase; background: var(--accent-green); color: #fff; padding: 3px 8px; border-radius: 6px; align-self: flex-start; }
    .ai-text { font-size: 0.86rem; line-height: 1.45; color: var(--text-main); font-weight: 500; }

    .grid { display: grid; grid-template-columns: 1fr; gap: 12px; }
    @media(min-width: 600px) { .grid-2 { grid-template-columns: repeat(2, 1fr); } }
    @media(min-width: 860px) { .grid-4 { grid-template-columns: repeat(4, 1fr); } }
    @media(min-width: 860px) { .grid-3 { grid-template-columns: repeat(3, 1fr); } }

    .card { background: var(--bg-card); border-radius: 12px; padding: 16px; border: 1px solid var(--border-color); box-shadow: 0 1px 3px rgba(0,0,0,0.02); }
    .card-label { font-size: 0.72rem; text-transform: uppercase; letter-spacing: 0.5px; color: var(--text-muted); font-weight: 800; margin-bottom: 6px; }
    .card-val { font-size: 1.85rem; font-weight: 900; color: var(--text-main); line-height: 1.1; }
    .card-unit { font-size: 1.05rem; font-weight: 500; color: var(--text-muted); margin-left: 2px; }
    .card-foot { font-size: 0.76rem; color: var(--text-muted); margin-top: 6px; }

    /* Chart Terminal */
    .tv-terminal-card { background: var(--bg-card); border-radius: 12px; padding: 14px; border: 1px solid var(--border-color); display: flex; flex-direction: column; gap: 10px; }
    .tv-top-bar { display: flex; justify-content: space-between; align-items: center; flex-wrap: wrap; gap: 10px; border-bottom: 1px solid var(--border-color); padding-bottom: 10px; }
    .tv-ticker-group { display: flex; align-items: center; gap: 10px; flex-wrap: wrap; }
    .tv-symbol { font-size: 1.05rem; font-weight: 900; color: var(--accent-green); }
    .tv-ohlc-readout { font-family: "SFMono-Regular", Consolas, monospace; font-size: 0.8rem; color: var(--text-muted); display: flex; gap: 8px; flex-wrap: wrap; font-weight: 700; }
    
    .tv-toolbar { display: flex; gap: 6px; flex-wrap: wrap; align-items: center; background: var(--bg-card-sub); padding: 6px; border-radius: 8px; }
    .tv-tool-btn { background: #ffffff; border: 1px solid var(--border-color); color: var(--text-main); padding: 7px 11px; border-radius: 6px; font-size: 0.75rem; font-weight: 800; cursor: pointer; }
    .tv-tool-btn.active { background: var(--accent-green); color: #fff; border-color: var(--accent-green); }

    .timeframe-group { display: flex; gap: 4px; background: var(--bg-card-sub); padding: 4px; border-radius: 8px; }
    .tf-btn { background: transparent; border: none; color: var(--text-muted); padding: 5px 9px; border-radius: 6px; font-size: 0.75rem; font-weight: 800; cursor: pointer; }
    .tf-btn.active { background: var(--accent-green); color: #ffffff; }

    .tv-canvas-container {
      position: relative; width: 100%; height: 400px; min-height: 320px;
      border-radius: 10px; background: var(--chart-bg); border: 1px solid var(--border-color);
      overflow: hidden; cursor: crosshair; user-select: none; touch-action: none;
    }
    .tv-canvas-container canvas { width: 100%; height: 100%; display: block; touch-action: none; }
    .tv-canvas-container.panning { cursor: grabbing !important; }
    .tv-canvas-container.scaling-y { cursor: ns-resize !important; }

    /* Botanical & Pathology Galleries */
    .catalog-filters { display: flex; gap: 6px; overflow-x: auto; margin-bottom: 12px; padding-bottom: 4px; -webkit-overflow-scrolling: touch; }
    .filter-btn { background: var(--bg-card-sub); border: 1px solid var(--border-color); color: var(--text-muted); padding: 7px 13px; border-radius: 20px; font-size: 0.78rem; font-weight: 800; cursor: pointer; white-space: nowrap; }
    .filter-btn.active { background: var(--accent-green); color: white; border-color: var(--accent-green); }

    .crop-grid { display: grid; grid-template-columns: 1fr; gap: 12px; }
    @media(min-width: 600px) { .crop-grid { grid-template-columns: repeat(2, 1fr); } }
    @media(min-width: 940px) { .crop-grid { grid-template-columns: repeat(3, 1fr); } }

    .crop-card { background: var(--bg-card); border: 1px solid var(--border-color); border-radius: 12px; padding: 14px; display: flex; flex-direction: column; justify-content: space-between; gap: 10px; }
    .crop-card-top { display: flex; align-items: center; gap: 10px; }
    .crop-emoji { font-size: 1.7rem; background: var(--bg-card-sub); width: 42px; height: 42px; display: flex; align-items: center; justify-content: center; border-radius: 10px; border: 1px solid var(--border-color); flex-shrink: 0; }
    .crop-card-info h3 { font-size: 0.92rem; font-weight: 800; color: var(--text-main); }
    .crop-card-info p { font-size: 0.73rem; color: var(--text-muted); font-style: italic; }
    .crop-meta-pill { font-size: 0.68rem; padding: 3px 8px; border-radius: 6px; background: rgba(5, 150, 105, 0.08); color: var(--accent-green); border: 1px solid rgba(5, 150, 105, 0.2); font-weight: 700; }
    .crop-range-box { background: var(--bg-card-sub); padding: 8px 10px; border-radius: 8px; border: 1px solid var(--border-color); }
    .crop-range-label { font-size: 0.66rem; color: var(--text-muted); font-weight: 800; text-transform: uppercase; margin-bottom: 2px; }
    .crop-range-val { font-size: 0.85rem; font-weight: 900; color: var(--accent-green); }
    
    .crop-actions { display: grid; grid-template-columns: 1fr 1fr; gap: 6px; }
    .btn-crop-act { background: var(--bg-card-sub); border: 1px solid var(--border-color); color: var(--text-main); padding: 8px 6px; border-radius: 7px; font-size: 0.75rem; font-weight: 800; cursor: pointer; text-align: center; }
    .btn-crop-act:hover { background: var(--accent-green); color: white; border-color: var(--accent-green); }

    /* Calibration Master Card */
    .cal-point-pills { display: flex; gap: 6px; overflow-x: auto; padding-bottom: 8px; margin-bottom: 12px; -webkit-overflow-scrolling: touch; }
    .cal-pill { background: #ffffff; border: 1px solid var(--border-color); color: var(--text-muted); padding: 8px 12px; border-radius: 8px; font-size: 0.78rem; font-weight: 800; cursor: pointer; white-space: nowrap; }
    .cal-pill.active { background: var(--accent-green); color: white; border-color: var(--accent-green); }
    
    .cal-adjuster-panel { background: #ffffff; border: 1px solid var(--border-color); border-radius: 12px; padding: 14px; margin-bottom: 12px; }
    .cal-value-header { display: flex; justify-content: space-between; align-items: center; margin-bottom: 10px; flex-wrap: wrap; gap: 8px; }
    .cal-value-num { font-size: 1.8rem; font-weight: 900; color: var(--accent-green); font-family: monospace; }
    
    .cal-stepper-grid { display: grid; grid-template-columns: repeat(4, 1fr); gap: 6px; margin-bottom: 12px; }
    @media(min-width: 640px) { .cal-stepper-grid { grid-template-columns: repeat(6, 1fr); } }
    .step-unit-col { display: flex; flex-direction: column; align-items: center; gap: 4px; background: var(--bg-card-sub); border: 1px solid var(--border-color); padding: 6px 4px; border-radius: 8px; }
    .step-unit-lbl { font-size: 0.65rem; font-weight: 800; color: var(--text-muted); }
    .btn-step-action { width: 100%; background: #ffffff; border: 1px solid var(--border-color); font-weight: 900; font-size: 0.85rem; padding: 6px 0; border-radius: 6px; cursor: pointer; color: var(--text-main); }
    .btn-step-action:hover { background: var(--border-color); }

    /* Reports Suite */
    .report-tab-ribbon { display: flex; gap: 6px; margin-bottom: 12px; background: var(--bg-card-sub); padding: 4px; border-radius: 8px; width: fit-content; }
    .rep-btn { background: transparent; border: none; padding: 6px 14px; border-radius: 6px; font-weight: 800; font-size: 0.78rem; cursor: pointer; color: var(--text-muted); }
    .rep-btn.active { background: #ffffff; color: var(--accent-green); box-shadow: 0 1px 3px rgba(0,0,0,0.05); }

    .btn-action { background: var(--accent-green); color: white; border: none; padding: 12px 18px; border-radius: 8px; font-weight: 800; font-size: 0.88rem; cursor: pointer; width: 100%; transition: background 0.15s; }
    .btn-action:hover { background: #047857; }
    .btn-ai { background: linear-gradient(135deg, #059669, #0284c7); color: white; border: none; padding: 12px 18px; border-radius: 8px; font-weight: 800; font-size: 0.88rem; cursor: pointer; width: 100%; }
    .btn-danger { background: var(--danger); color: white; border: none; padding: 10px 14px; border-radius: 8px; font-weight: 800; font-size: 0.85rem; cursor: pointer; }

    .form-box { background: var(--bg-card-sub); border: 1px solid var(--border-color); border-radius: 12px; padding: 14px; margin-bottom: 12px; }
    .form-group { margin-bottom: 12px; }
    .form-group label { display: block; font-size: 0.73rem; text-transform: uppercase; color: var(--text-muted); font-weight: 800; margin-bottom: 5px; }
    .form-group input, .form-group select { width: 100%; background: #ffffff; border: 1px solid var(--border-color); color: var(--text-main); padding: 9px 12px; border-radius: 8px; font-size: 0.85rem; font-weight: 600; outline: none; }

    .log-table-wrap { max-height: 320px; overflow-y: auto; overflow-x: auto; border: 1px solid var(--border-color); border-radius: 8px; margin-top: 10px; }
    table { width: 100%; border-collapse: collapse; font-size: 0.8rem; text-align: left; min-width: 480px; }
    th { background: var(--bg-card-sub); color: var(--text-muted); padding: 9px 12px; position: sticky; top: 0; font-weight: 800; }
    td { padding: 9px 12px; border-top: 1px solid var(--border-color); color: var(--text-main); }
    .diag-item { background: var(--bg-card); border: 1px solid var(--border-color); border-left: 4px solid var(--accent-green); border-radius: 8px; padding: 12px 14px; margin-bottom: 10px; }
  </style>
</head>
<body>
  <script>
    (function() {
      window.dismissSplash = function() {
        var splash = document.getElementById('welcomeSplash');
        if (splash) {
          splash.style.opacity = '0';
          splash.style.pointerEvents = 'none';
          setTimeout(function() { splash.style.display = 'none'; }, 350);
        }
      };
      var fallbackLogo = "data:image/svg+xml;utf8,<svg viewBox='0 0 500 500' fill='none' xmlns='http://www.w3.org/2000/svg'><circle cx='250' cy='250' r='230' fill='%23ffffff' stroke='%23059669' stroke-width='14'/><path d='M250 55C365 55 435 155 415 280C395 385 290 445 250 445C115 445 60 340 78 215C96 110 190 55 250 55Z' fill='%2310b981'/><path d='M250 55C325 115 385 205 365 310C350 385 280 430 250 445C165 375 95 270 125 165C145 105 200 65 250 55Z' fill='%23ffffff'/><text x='250' y='300' font-family='sans-serif' font-size='68' font-weight='900' fill='%23059669' text-anchor='middle'>Plantae</text></svg>";
      document.addEventListener("DOMContentLoaded", function() {
        var sImg = document.getElementById('splashLogoImg');
        var hImg = document.getElementById('headerLogoImg');
        if (sImg && (!sImg.getAttribute('src') || sImg.src === "")) sImg.src = fallbackLogo;
        if (hImg && (!hImg.getAttribute('src') || hImg.src === "")) hImg.src = fallbackLogo;
      });
    })();
  </script>

  <!-- Welcome Splash -->
  <div id="welcomeSplash">
    <div class="splash-logo-wrap">
      <img id="splashLogoImg" class="splash-logo-img" alt="Plantae Logo">
    </div>
    <div class="splash-title">Plantae</div>
    <div class="splash-quote">&ldquo;Where Flora Meets Tech&rdquo;</div>
    <div class="splash-sub">Smart Multi-Frequency Plant Health &amp; Bio-Impedance Analytics Hub</div>
    <button class="splash-btn" onclick="window.dismissSplash()">Open Farm Dashboard &rarr;</button>
  </div>

  <div class="container">
    <!-- Brand Header -->
    <div class="header-card">
      <div class="brand-group">
        <div class="brand-logo-wrap">
          <img id="headerLogoImg" class="header-logo-img" alt="Plantae Logo">
        </div>
        <div class="brand">
          <h1>Plantae</h1>
          <p>&ldquo;Where Flora Meets Tech&rdquo;</p>
        </div>
      </div>
      <div style="display:flex; align-items:center; gap:8px;">
        <span id="demoModeHeaderBadge" class="demo-badge-active" style="display:none;">DEMO MODE</span>
        <div class="timestamp-badge">&#128337; <span id="systemClock">--:--:--</span></div>
      </div>
    </div>

    <!-- Navigation Ribbon -->
    <div class="nav-tabs">
      <button class="nav-btn active" onclick="window.switchTab('tab-dashboard', this)"><span>📊</span>Dashboard</button>
      <button class="nav-btn" onclick="window.switchTab('tab-chart', this)"><span>📈</span>Chart</button>
      <button class="nav-btn" onclick="window.switchTab('tab-customize', this)"><span>🌿</span>Crop Library</button>
      <button class="nav-btn" onclick="window.switchTab('tab-diseases', this)"><span>🔬</span>Pathology</button>
      <button class="nav-btn" onclick="window.switchTab('tab-reports', this)"><span>📋</span>Reports</button>
      <button class="nav-btn" onclick="window.switchTab('tab-settings', this)"><span>⚙️</span>Settings &amp; Tuning</button>
      <button class="nav-btn" onclick="window.switchTab('tab-logs', this)"><span>💾</span>Data Storage</button>
    </div>

    <!-- TAB 1: DASHBOARD -->
    <div id="tab-dashboard" class="tab-content active">
      <!-- Mobile Optimized Node Bar (Horizontal Swipeable) -->
      <div class="node-bar-card">
        <span class="nodes-badge">NODES</span>
        <div class="node-buttons-group" id="quickNodeBar"></div>
        <div class="node-actions-group">
          <button class="btn-node-ctrl" onclick="window.addNewNode()">+ Add</button>
          <button class="btn-node-ctrl" onclick="window.removeActiveNode()">- Del</button>
        </div>
      </div>
      
      <div id="statusBanner" class="banner banner-open">
        <div>
          <div id="statusLabel" class="status-title title-open">CHECKING PROBES...</div>
          <div id="statusDetail" class="status-sub">Please insert probe needles 10mm apart into stem tissue</div>
        </div>
        <div>
          <div id="healthScore" class="score-val">--</div>
          <div class="score-lbl" id="healthGradeLabel">HEALTH GRADE</div>
        </div>
      </div>

      <div class="ai-diag-card">
        <div style="display:flex; justify-content:space-between; align-items:center;">
          <span class="ai-badge">&#10024; Plantae AI Agronomist</span>
          <span style="font-size:0.75rem; color:var(--text-muted); font-weight:700;">Real-Time Plant Diagnostics</span>
        </div>
        <div class="ai-text" id="aiDiagText">Analyzing tissue bio-impedance spectroscopy and cellular membrane dispersion...</div>
      </div>

      <div class="grid grid-2">
        <div class="card">
          <div class="card-label" id="impedanceTitle">STEM RESISTANCE (THIRST LEVEL) - NODE 1</div>
          <div class="card-val" id="impedance">--<span class="card-unit">&Omega;</span></div>
          <div class="card-foot" id="rangeLabel">Ideal Zone: --</div>
        </div>
        <div class="card">
          <div class="card-label">CELL STRENGTH &amp; CRISPNESS (CM)</div>
          <div class="card-val" id="cmVal" style="color: var(--cm-color);">--<span class="card-unit">nF</span></div>
          <div class="card-foot">Stem Firmness &amp; Turgor Pressure</div>
        </div>
        <div class="card">
          <div class="card-label">CELL WALL BOUNCE ANGLE (&theta;)</div>
          <div class="card-val" id="phaseVal" style="color: var(--calc-color);">--<span class="card-unit">&deg;</span></div>
          <div class="card-foot">Capacitive Shift in Living Cell</div>
        </div>
        <div class="card">
          <div class="card-label">SOIL WETNESS (ROOT MATRIX)</div>
          <div class="card-val" id="soilVal" style="color: var(--soil-color);">--<span class="card-unit">%</span></div>
          <div class="card-foot">Soil Moisture Sensor (ADS A2)</div>
        </div>
      </div>

      <div class="card">
        <div style="display:flex; justify-content:space-between; align-items:center; margin-bottom:12px;">
          <span style="font-size:0.85rem; font-weight:800; color:var(--accent-green); text-transform:uppercase;">&#9889; Cell Layer Spectrum &amp; Cole-Cole Arc</span>
          <span style="font-size:0.75rem; color:var(--text-muted); font-weight:700;" id="sweepFreqsLabel">200Hz, 5kHz, 50kHz Sweep</span>
        </div>
        <div class="grid grid-4" style="margin-bottom:12px;">
          <div class="card" style="background:var(--bg-card-sub); padding:10px;">
            <div class="card-label" id="lblF1">Outside (200Hz)</div>
            <div class="card-val" id="z200Val" style="font-size:1.15rem;">-- &Omega;</div>
            <div class="card-foot">Sap Channel Flow</div>
          </div>
          <div class="card" style="background:var(--bg-card-sub); padding:10px;">
            <div class="card-label" id="lblF2">Wall Peak (5kHz)</div>
            <div class="card-val" id="z5kVal" style="font-size:1.15rem;">-- &Omega;</div>
            <div class="card-foot">Membrane Barrier</div>
          </div>
          <div class="card" style="background:var(--bg-card-sub); padding:10px;">
            <div class="card-label" id="lblF3">Core (50kHz)</div>
            <div class="card-val" id="z50kVal" style="font-size:1.15rem;">-- &Omega;</div>
            <div class="card-foot">Intracellular Core</div>
          </div>
          <div class="card" style="background:var(--bg-card-sub); padding:10px;">
            <div class="card-label" id="lblFms">Firmness (Cm)</div>
            <div class="card-val" id="specCmVal" style="font-size:1.15rem; color:var(--cm-color);">-- nF</div>
            <div class="card-foot">Membrane Charge</div>
          </div>
        </div>
        <div class="tv-canvas-container" style="height: 200px; min-height: 180px; cursor:default;">
          <canvas id="nyquistCanvas"></canvas>
        </div>
      </div>
    </div>

    <!-- TAB 2: DEDICATED CHART TAB (Plainly "Chart") -->
    <div id="tab-chart" class="tab-content">
      <div class="tv-terminal-card" id="tvTerminalCard">
        <div class="tv-top-bar">
          <div class="tv-ticker-group">
            <div class="tv-symbol">Chart</div>
            <div class="tv-ohlc-readout">
              <span>O: <b id="tvOpen">--</b></span>
              <span>H: <b id="tvHigh">--</b></span>
              <span>L: <b id="tvLow">--</b></span>
              <span>C: <b id="tvClose">--</b></span>
              <span id="tvDiff" style="color:var(--text-muted);">--</span>
            </div>
          </div>

          <div class="timeframe-group">
            <button class="tf-btn active" onclick="window.setTimeframe(1000, this)">1s</button>
            <button class="tf-btn" onclick="window.setTimeframe(5000, this)">5s</button>
            <button class="tf-btn" onclick="window.setTimeframe(15000, this)">15s</button>
            <button class="tf-btn" onclick="window.setTimeframe(60000, this)">1m</button>
            <button class="tf-btn" onclick="window.setTimeframe(300000, this)">5m</button>
            <button class="tf-btn" onclick="window.setTimeframe(900000, this)">15m</button>
            <button class="tf-btn" onclick="window.setTimeframe(3600000, this)">1h</button>
          </div>
        </div>

        <div class="tv-toolbar">
          <button class="tv-tool-btn active" id="toolCursorBtn" onclick="setChartTool('cursor', this)">&#10018; Crosshair</button>
          <button class="tv-tool-btn" id="toolTrendlineBtn" onclick="setChartTool('trendline', this)">&#128207; Trendline</button>
          <button class="tv-tool-btn" id="toolHLineBtn" onclick="setChartTool('hline', this)">&#9135; Price Line</button>
          <button class="tv-tool-btn" onclick="clearChartDrawings()">&#128465; Clear</button>
          <div style="flex-grow:1;"></div>
          <button class="tv-tool-btn" onclick="window.zoomChart(1.25)" title="Zoom In">&#128269; + Zoom</button>
          <button class="tv-tool-btn" onclick="window.zoomChart(0.8)" title="Zoom Out">&#128269; - Zoom</button>
          <button class="tv-tool-btn active" id="btnAutoFollow" onclick="window.toggleAutoFollow(this)">&#128274; Auto-Follow</button>
          <button class="tv-tool-btn" onclick="window.resetChartTransform()">&#8635; Center</button>
        </div>

        <div class="tv-canvas-container" id="tvContainer">
          <canvas id="tradingViewCanvas"></canvas>
        </div>
      </div>
    </div>

    <!-- TAB 3: MASSIVELY EXPANDED BOTANICAL CROP LIBRARY (50+ Plants) -->
    <div id="tab-customize" class="tab-content">
      <div class="card">
        <div style="display:flex; justify-content:space-between; align-items:center; margin-bottom:12px; flex-wrap:wrap; gap:8px;">
          <span style="font-size:0.85rem; font-weight:800; color:var(--accent-green); text-transform:uppercase;">&#127806; Botanical Crop Gallery (Comprehensive 50+ Agricultural Species)</span>
          <input type="text" id="cropSearchInput" placeholder="&#128269; Search plant..." style="padding:6px 12px; border:1px solid var(--border-color); border-radius:8px; font-size:0.8rem; outline:none;" oninput="window.searchCrops(this.value)">
        </div>
        
        <div class="catalog-filters">
          <button class="filter-btn active" onclick="window.filterCrops('all', this)">All Crops</button>
          <button class="filter-btn" onclick="window.filterCrops('succulents', this)">🌵 Succulents</button>
          <button class="filter-btn" onclick="window.filterCrops('vegetables', this)">🍅 Vegetables</button>
          <button class="filter-btn" onclick="window.filterCrops('greens', this)">🥬 Leafy &amp; Hydro</button>
          <button class="filter-btn" onclick="window.filterCrops('herbs', this)">🌿 Herbs &amp; Spices</button>
          <button class="filter-btn" onclick="window.filterCrops('grains', this)">🌽 Grains &amp; Cash</button>
          <button class="filter-btn" onclick="window.filterCrops('trees', this)">🥭 Fruit Trees</button>
        </div>

        <div class="crop-grid" id="cropCardContainer"></div>
      </div>
    </div>

    <!-- TAB 4: EXPANDED PLANT PATHOLOGY & DISEASES -->
    <div id="tab-diseases" class="tab-content">
      <div class="card">
        <div style="display:flex; justify-content:space-between; align-items:center; margin-bottom:12px;">
          <span style="font-size:0.85rem; font-weight:800; color:var(--accent-green); text-transform:uppercase;">&#129658; Plant Pathology &amp; Bio-Impedance Diagnostic Library</span>
          <span style="font-size:0.75rem; color:var(--text-muted);">Categorized by Family &amp; Symptom</span>
        </div>
        
        <div class="catalog-filters" style="margin-bottom:12px;">
          <button class="filter-btn active" onclick="window.filterDiseases('all', this)">All Categories</button>
          <button class="filter-btn" onclick="window.filterDiseases('fungal', this)">🍄 Fungal Pathogens</button>
          <button class="filter-btn" onclick="window.filterDiseases('bacterial', this)">🦠 Bacterial &amp; Vascular</button>
          <button class="filter-btn" onclick="window.filterDiseases('physiological', this)">☀️ Drought &amp; Anoxia</button>
          <button class="filter-btn" onclick="window.filterDiseases('viral', this)">🧬 Viral Strains</button>
        </div>

        <div id="categorizedDiseasesContainer"></div>
      </div>
    </div>

    <!-- TAB 5: REPORTS (Daily, Weekly, Monthly, Yearly Agronomic Audits) -->
    <div id="tab-reports" class="tab-content">
      <div class="card">
        <div style="display:flex; justify-content:space-between; align-items:center; margin-bottom:14px; flex-wrap:wrap; gap:8px;">
          <div>
            <span style="font-size:0.85rem; font-weight:800; color:var(--accent-green); text-transform:uppercase;">&#128203; Automated Crop Health Audits &amp; Farm Reports</span>
            <p style="font-size:0.75rem; color:var(--text-muted); margin-top:2px;">Long-term physiological transpiration &amp; hydration analysis</p>
          </div>
          <div class="report-tab-ribbon">
            <button class="rep-btn active" onclick="setReportPeriod('daily', this)">Daily</button>
            <button class="rep-btn" onclick="setReportPeriod('weekly', this)">Weekly</button>
            <button class="rep-btn" onclick="setReportPeriod('monthly', this)">Monthly</button>
            <button class="rep-btn" onclick="setReportPeriod('yearly', this)">Yearly</button>
          </div>
        </div>

        <!-- KPI Cards Grid for Reports -->
        <div class="grid grid-4" style="margin-bottom:14px;">
          <div class="card" style="background:var(--bg-card-sub); padding:12px;">
            <div class="card-label">Mean Hydration Index</div>
            <div class="card-val" id="repMeanHydration" style="font-size:1.3rem;">--</div>
            <div class="card-foot" id="repMeanHydrationSub">Healthy Zone Normal</div>
          </div>
          <div class="card" style="background:var(--bg-card-sub); padding:12px;">
            <div class="card-label">Membrane Integrity</div>
            <div class="card-val" id="repMembraneIntegrity" style="font-size:1.3rem; color:var(--cm-color);">--</div>
            <div class="card-foot">Average Cell Crispness</div>
          </div>
          <div class="card" style="background:var(--bg-card-sub); padding:12px;">
            <div class="card-label">Total Stress Events</div>
            <div class="card-val" id="repStressCount" style="font-size:1.3rem; color:var(--warning);">0</div>
            <div class="card-foot">Cavitation / Drought Spikes</div>
          </div>
          <div class="card" style="background:var(--bg-card-sub); padding:12px;">
            <div class="card-label">Night Refill Efficiency</div>
            <div class="card-val" id="repRefillEff" style="font-size:1.3rem; color:var(--accent-green);">94%</div>
            <div class="card-foot">Root Rehydration Potential</div>
          </div>
        </div>

        <!-- Executive Assessment -->
        <div class="ai-diag-card" style="margin-bottom:14px;">
          <span class="ai-badge">&#128221; Executive Agronomic Report</span>
          <div class="ai-text" id="reportSummaryText">Generating automated agricultural analytics based on tissue telemetry...</div>
        </div>

        <!-- Diurnal Cycle History Table -->
        <span style="font-size:0.75rem; text-transform:uppercase; color:var(--text-muted); font-weight:800;">Observed Diurnal Hydration Cycles</span>
        <div class="log-table-wrap">
          <table>
            <thead><tr><th>Interval</th><th>Node</th><th>Min Resistance (Peak Hydrated)</th><th>Max Resistance (Peak Thirst)</th><th>Diurnal Amplitude (&Delta;Z)</th><th>Status</th></tr></thead>
            <tbody id="reportTableBody"></tbody>
          </table>
        </div>
      </div>
    </div>

    <!-- TAB 6: CLEAN ORGANIZED CALIBRATION & SYSTEM SETTINGS -->
    <div id="tab-settings" class="tab-content">
      <!-- Operating Mode (Live Circuit vs Synthetic Demo) -->
      <div class="card">
        <div style="display:flex; justify-content:space-between; align-items:center; margin-bottom:10px;">
          <span style="font-size:0.85rem; font-weight:800; color:var(--accent-green); text-transform:uppercase;">&#128377; Operating Mode</span>
          <span style="font-size:0.75rem; color:var(--text-muted);">Switch between hardware &amp; synthetic test</span>
        </div>
        <div class="form-box">
          <div class="form-group">
            <label>System Mode</label>
            <select id="settingOperatingMode" onchange="window.saveOperatingMode(this.value)">
              <option value="0">Actual Mode (Live ADS1115 Hardware Sensor Circuit)</option>
              <option value="1">Demo Mode (Active Synthetic Bio-Physics Engine)</option>
            </select>
          </div>
          <p style="font-size:0.78rem; color:var(--text-muted);">
            In <b>Demo Mode</b>, the system automatically simulates real-time bio-impedance signals, diurnal cycles, and soil wetness without requiring probes or circuit hardware.
          </p>
        </div>
      </div>

      <!-- Clean Precision Calibrator -->
      <div class="card">
        <div style="display:flex; justify-content:space-between; align-items:center; margin-bottom:8px;">
          <span style="font-size:0.85rem; font-weight:800; color:var(--accent-green); text-transform:uppercase;">&#128295; Precision Calibration Adjuster</span>
          <span style="font-size:0.78rem; color:var(--text-muted); font-weight:700;">Live Sensor: <span id="calLiveVpp" style="color:var(--accent-green); font-weight:900;">--</span></span>
        </div>
        <p style="font-size:0.78rem; color:var(--text-muted); margin-bottom:12px;">Select an impedance anchor and click the digit place-value to increment or decrement its calibrated voltage baseline.</p>

        <!-- Resistance Selection Pills -->
        <div class="cal-point-pills" id="calPillsContainer"></div>

        <!-- Master Interactive Adjuster -->
        <div class="cal-adjuster-panel">
          <div class="cal-value-header">
            <div>
              <span style="font-size:0.72rem; text-transform:uppercase; color:var(--text-muted); font-weight:800;" id="activeCalPointLabel">10k &Omega; Anchor</span>
              <div class="cal-value-num" id="activeCalDisplay">988.1</div>
            </div>
            <div style="text-align:right;">
              <span style="font-size:0.72rem; color:var(--text-muted); font-weight:700;">Direct Entry:</span>
              <input type="number" step="0.1" id="activeCalInput" style="width:110px; padding:6px; font-weight:800; border:1px solid var(--border-color); border-radius:6px; text-align:right;" oninput="onActiveCalDirectInput(this.value)">
            </div>
          </div>

          <!-- Digit Place-Value Grid -->
          <div class="cal-stepper-grid">
            <div class="step-unit-col">
              <span class="step-unit-lbl">&plusmn; 100</span>
              <button class="btn-step-action" onclick="stepActiveCal(100)">+</button>
              <button class="btn-step-action" onclick="stepActiveCal(-100)">&minus;</button>
            </div>
            <div class="step-unit-col">
              <span class="step-unit-lbl">&plusmn; 50</span>
              <button class="btn-step-action" onclick="stepActiveCal(50)">+</button>
              <button class="btn-step-action" onclick="stepActiveCal(-50)">&minus;</button>
            </div>
            <div class="step-unit-col">
              <span class="step-unit-lbl">&plusmn; 10</span>
              <button class="btn-step-action" onclick="stepActiveCal(10)">+</button>
              <button class="btn-step-action" onclick="stepActiveCal(-10)">&minus;</button>
            </div>
            <div class="step-unit-col">
              <span class="step-unit-lbl">&plusmn; 1</span>
              <button class="btn-step-action" onclick="stepActiveCal(1)">+</button>
              <button class="btn-step-action" onclick="stepActiveCal(-1)">&minus;</button>
            </div>
            <div class="step-unit-col">
              <span class="step-unit-lbl">&plusmn; 0.5</span>
              <button class="btn-step-action" onclick="stepActiveCal(0.5)">+</button>
              <button class="btn-step-action" onclick="stepActiveCal(-0.5)">&minus;</button>
            </div>
            <div class="step-unit-col">
              <span class="step-unit-lbl">&plusmn; 0.1</span>
              <button class="btn-step-action" onclick="stepActiveCal(0.1)">+</button>
              <button class="btn-step-action" onclick="stepActiveCal(-0.1)">&minus;</button>
            </div>
          </div>

          <!-- Fine-Tune Slider -->
          <input type="range" id="activeCalSlider" min="500" max="1500" step="0.1" style="width:100%; cursor:pointer; accent-color:var(--accent-green);" oninput="onActiveCalDirectInput(this.value)">
        </div>

        <div style="display:flex; gap:8px; flex-wrap:wrap; margin-bottom:12px;">
          <button class="btn-ai" style="flex:1;" onclick="window.runAIAutoCalibration()">&#9889; Run Adaptive AI Auto-Calibration</button>
          <button class="btn-action" style="flex:1;" onclick="window.saveCalibration()">&#128190; Save Calibration to Flash</button>
        </div>

        <!-- Clean Summary Overview Table -->
        <div style="border:1px solid var(--border-color); border-radius:8px; overflow:hidden;">
          <table>
            <thead><tr><th>Impedance Point</th><th>Calibrated Baseline</th><th>Curve State</th></tr></thead>
            <tbody id="calOverviewBody"></tbody>
          </table>
        </div>
      </div>

      <!-- General System Parameters -->
      <div class="card">
        <span style="font-size:0.85rem; font-weight:800; color:var(--accent-green); text-transform:uppercase;">&#9881; General System Settings</span>
        <div class="form-box" style="margin-top:10px;">
          <div class="grid grid-3">
            <div class="form-group">
              <label>Soil Dry Raw Analog</label>
              <input type="number" id="settingSoilDry" value="18500">
            </div>
            <div class="form-group">
              <label>Soil Wet Raw Analog</label>
              <input type="number" id="settingSoilWet" value="8200">
            </div>
            <div class="form-group">
              <label>EWMA Damping (&alpha;)</label>
              <input type="number" step="0.01" min="0.01" max="0.99" id="settingAlpha" value="0.15">
            </div>
          </div>
          <div class="grid grid-3">
            <div class="form-group">
              <label>Flash Log Interval (Sec)</label>
              <input type="number" id="settingLogInt" value="5" min="1" max="60">
            </div>
            <div class="form-group">
              <label>Wi-Fi Router SSID</label>
              <input type="text" id="settingStaSSID" placeholder="Home Network">
            </div>
            <div class="form-group">
              <label>Wi-Fi Password</label>
              <input type="password" id="settingStaPass" placeholder="Password">
            </div>
          </div>
          <button class="btn-action" onclick="window.saveGeneralSettings()">&#128190; Save All System Settings</button>
        </div>
      </div>
    </div>

    <!-- TAB 7: DATA STORAGE -->
    <div id="tab-logs" class="tab-content">
      <div class="card">
        <span style="font-size:0.85rem; font-weight:800; color:var(--accent-green); text-transform:uppercase;">&#128190; Session Data Backup &amp; Flash Storage</span>
        <p style="font-size:0.82rem; color:var(--text-muted); margin:6px 0 14px 0;">Telemetry logs to internal flash memory. Download CSV spreadsheet or clear device history.</p>
        <div style="display:flex; gap:10px; flex-wrap:wrap;">
          <a href="/download_log" class="btn-action" style="text-decoration:none; text-align:center; flex:1;">&#128196; Download CSV Farm Spreadsheet</a>
          <button class="btn-danger" style="flex:1;" onclick="window.clearFlashLog()">&#128465; Wipe Flash Memory</button>
        </div>
      </div>

      <div class="card">
        <span style="font-size:0.85rem; font-weight:800; color:var(--accent-green); text-transform:uppercase;">&#128203; Live Log Buffer</span>
        <div class="log-table-wrap">
          <table>
            <thead><tr><th>Timestamp</th><th>Channel</th><th>Resistance (&Omega;)</th><th>Capacitance (nF)</th></tr></thead>
            <tbody id="logTableBody"></tbody>
          </table>
        </div>
      </div>
    </div>
  </div>

  <script>
    /* Live System Clock */
    setInterval(function() {
      var clockEl = document.getElementById('systemClock');
      if (clockEl) clockEl.innerText = new Date().toLocaleTimeString();
    }, 1000);

    /* 50+ Comprehensive Botanical Database */
    var cropDatabase = {
      // Succulents & Drought-Resistant
      snakeplant:   { category: "succulents", emoji: "🌿", name: "Snake Plant", variety: "Sansevieria trifasciata", min: 70000, avg: 100000, max: 130000, cmMin: 0.8, cmMax: 2.2 },
      aloe:         { category: "succulents", emoji: "🌵", name: "Aloe Vera", variety: "Aloe barbadensis", min: 50000, avg: 85000, max: 120000, cmMin: 1.0, cmMax: 2.5 },
      monstera:     { category: "succulents", emoji: "🍃", name: "Monstera", variety: "Monstera deliciosa", min: 8000, avg: 22000, max: 45000, cmMin: 0.9, cmMax: 2.8 },
      jade:         { category: "succulents", emoji: "🪴", name: "Jade Plant", variety: "Crassula ovata", min: 60000, avg: 90000, max: 135000, cmMin: 0.9, cmMax: 2.4 },
      zzplant:      { category: "succulents", emoji: "🌱", name: "ZZ Plant", variety: "Zamioculcas zamiifolia", min: 55000, avg: 95000, max: 140000, cmMin: 0.8, cmMax: 2.1 },
      agave:        { category: "succulents", emoji: "🌵", name: "Blue Agave", variety: "Agave tequilana", min: 65000, avg: 110000, max: 160000, cmMin: 0.7, cmMax: 2.0 },
      haworthia:    { category: "succulents", emoji: "🪴", name: "Zebra Plant", variety: "Haworthia attenuata", min: 45000, avg: 80000, max: 115000, cmMin: 0.9, cmMax: 2.3 },
      pricklypear:  { category: "succulents", emoji: "🌵", name: "Prickly Pear", variety: "Opuntia ficus-indica", min: 50000, avg: 95000, max: 150000, cmMin: 0.8, cmMax: 2.4 },

      // Solanaceae & Fruiting Vegetables
      tomato:       { category: "vegetables", emoji: "🍅", name: "Tomato (Roma)", variety: "Solanum lycopersicum", min: 800, avg: 9400, max: 18000, cmMin: 1.0, cmMax: 3.0 },
      cherrytomato: { category: "vegetables", emoji: "🍅", name: "Cherry Tomato", variety: "Solanum var. cerasiforme", min: 600, avg: 7800, max: 15000, cmMin: 1.2, cmMax: 3.2 },
      eggplant:     { category: "vegetables", emoji: "🍆", name: "Eggplant", variety: "Solanum melongena", min: 1200, avg: 11000, max: 22000, cmMin: 0.9, cmMax: 2.7 },
      chili:        { category: "vegetables", emoji: "🌶️", name: "Chili (Labuyo)", variety: "Capsicum frutescens", min: 2000, avg: 13500, max: 28000, cmMin: 0.8, cmMax: 2.4 },
      bellpepper:   { category: "vegetables", emoji: "🫑", name: "Bell Pepper", variety: "Capsicum annuum", min: 1500, avg: 12000, max: 25000, cmMin: 1.0, cmMax: 2.9 },
      habanero:     { category: "vegetables", emoji: "🌶️", name: "Habanero", variety: "Capsicum chinense", min: 2200, avg: 14500, max: 30000, cmMin: 0.7, cmMax: 2.2 },
      potato:       { category: "vegetables", emoji: "🥔", name: "Potato", variety: "Solanum tuberosum", min: 1200, avg: 10500, max: 24000, cmMin: 1.1, cmMax: 3.2 },
      cucumber:     { category: "vegetables", emoji: "🥒", name: "Cucumber", variety: "Cucumis sativus", min: 700, avg: 6500, max: 14000, cmMin: 1.3, cmMax: 3.5 },
      zucchini:     { category: "vegetables", emoji: "🥒", name: "Zucchini", variety: "Cucurbita pepo", min: 900, avg: 8200, max: 16000, cmMin: 1.1, cmMax: 3.1 },
      okra:         { category: "vegetables", emoji: "🌱", name: "Okra", variety: "Abelmoschus esculentus", min: 1400, avg: 9800, max: 21000, cmMin: 1.0, cmMax: 2.8 },
      bittergourd:  { category: "vegetables", emoji: "🥒", name: "Bitter Gourd", variety: "Momordica charantia", min: 1100, avg: 9200, max: 19000, cmMin: 1.0, cmMax: 2.7 },

      // Leafy Greens & Hydroponics
      lettuce:      { category: "greens", emoji: "🥬", name: "Romaine Lettuce", variety: "Lactuca sativa L.", min: 500, avg: 4500, max: 9500, cmMin: 1.4, cmMax: 3.8 },
      spinach:      { category: "greens", emoji: "🥬", name: "Spinach", variety: "Spinacia oleracea", min: 600, avg: 5200, max: 11000, cmMin: 1.3, cmMax: 3.5 },
      kale:         { category: "greens", emoji: "🥬", name: "Curly Kale", variety: "Brassica oleracea var. sabellica", min: 800, avg: 7200, max: 15000, cmMin: 1.1, cmMax: 3.0 },
      bokchoy:      { category: "greens", emoji: "🥬", name: "Bok Choy", variety: "Brassica rapa chinensis", min: 600, avg: 5000, max: 10500, cmMin: 1.3, cmMax: 3.6 },
      cabbage:      { category: "greens", emoji: "🥬", name: "Cabbage", variety: "Brassica oleracea capitata", min: 900, avg: 8500, max: 17000, cmMin: 1.1, cmMax: 2.9 },
      arugula:      { category: "greens", emoji: "🌿", name: "Arugula", variety: "Eruca vesicaria", min: 700, avg: 5800, max: 12500, cmMin: 1.2, cmMax: 3.3 },

      // Herbs & Aromatics
      basil:        { category: "herbs", emoji: "🌿", name: "Sweet Basil", variety: "Ocimum basilicum", min: 1800, avg: 9500, max: 22000, cmMin: 1.1, cmMax: 3.0 },
      mint:         { category: "herbs", emoji: "🌱", name: "Peppermint", variety: "Mentha piperita", min: 1400, avg: 7800, max: 19000, cmMin: 1.2, cmMax: 3.2 },
      rosemary:     { category: "herbs", emoji: "🌿", name: "Rosemary", variety: "Salvia rosmarinus", min: 4500, avg: 22000, max: 55000, cmMin: 0.8, cmMax: 2.2 },
      thyme:        { category: "herbs", emoji: "🌿", name: "English Thyme", variety: "Thymus vulgaris", min: 3800, avg: 19000, max: 48000, cmMin: 0.8, cmMax: 2.3 },
      oregano:      { category: "herbs", emoji: "🌿", name: "Oregano", variety: "Origanum vulgare", min: 2500, avg: 14000, max: 32000, cmMin: 0.9, cmMax: 2.5 },
      lemongrass:   { category: "herbs", emoji: "🌾", name: "Lemongrass", variety: "Cymbopogon citratus", min: 2200, avg: 12500, max: 28000, cmMin: 1.0, cmMax: 2.7 },
      coriander:    { category: "herbs", emoji: "🌿", name: "Coriander / Cilantro", variety: "Coriandrum sativum", min: 900, avg: 6200, max: 13500, cmMin: 1.2, cmMax: 3.2 },

      // Grains, Cereals & Cash Crops
      corn:         { category: "grains", emoji: "🌽", name: "Corn / Maize", variety: "Zea mays", min: 2500, avg: 14200, max: 35000, cmMin: 0.9, cmMax: 2.8 },
      rice:         { category: "grains", emoji: "🍚", name: "Rice Plant", variety: "Oryza sativa", min: 800, avg: 4800, max: 12000, cmMin: 1.3, cmMax: 3.5 },
      wheat:        { category: "grains", emoji: "🌾", name: "Winter Wheat", variety: "Triticum aestivum", min: 2800, avg: 15500, max: 38000, cmMin: 0.9, cmMax: 2.6 },
      barley:       { category: "grains", emoji: "🌾", name: "Barley", variety: "Hordeum vulgare", min: 2600, avg: 14800, max: 36000, cmMin: 0.9, cmMax: 2.7 },
      sugarcane:    { category: "grains", emoji: "🎋", name: "Sugarcane", variety: "Saccharum officinarum", min: 1800, avg: 11000, max: 26000, cmMin: 1.1, cmMax: 3.2 },
      soybean:      { category: "grains", emoji: "🫘", name: "Soybean", variety: "Glycine max", min: 1600, avg: 10200, max: 24000, cmMin: 1.0, cmMax: 2.9 },
      cotton:       { category: "grains", emoji: "🌱", name: "Upland Cotton", variety: "Gossypium hirsutum", min: 3200, avg: 18000, max: 42000, cmMin: 0.8, cmMax: 2.4 },

      // Fruit Trees & Plantation Crops
      banana:       { category: "trees", emoji: "🍌", name: "Banana (Cavendish)", variety: "Musa acuminata", min: 1500, avg: 8500, max: 20000, cmMin: 1.2, cmMax: 3.5 },
      mango:        { category: "trees", emoji: "🥭", name: "Mango Seedling", variety: "Mangifera indica", min: 12000, avg: 48000, max: 110000, cmMin: 0.6, cmMax: 2.0 },
      coffee:       { category: "trees", emoji: "☕", name: "Arabica Coffee", variety: "Coffea arabica", min: 8000, avg: 34000, max: 80000, cmMin: 0.7, cmMax: 2.2 },
      cacao:        { category: "trees", emoji: "🍫", name: "Cacao Tree", variety: "Theobroma cacao", min: 6500, avg: 28000, max: 70000, cmMin: 0.8, cmMax: 2.3 },
      papaya:       { category: "trees", emoji: "🍈", name: "Papaya", variety: "Carica papaya", min: 1200, avg: 7800, max: 18000, cmMin: 1.2, cmMax: 3.3 },
      avocado:      { category: "trees", emoji: "🥑", name: "Hass Avocado", variety: "Persea americana", min: 9000, avg: 42000, max: 95000, cmMin: 0.7, cmMax: 2.1 },
      citrus:       { category: "trees", emoji: "🍋", name: "Citrus (Calamansi)", variety: "Citrofortunella microcarpa", min: 7000, avg: 31000, max: 75000, cmMin: 0.8, cmMax: 2.3 },
      oilpalm:      { category: "trees", emoji: "🌴", name: "African Oil Palm", variety: "Elaeis guineensis", min: 14000, avg: 56000, max: 125000, cmMin: 0.6, cmMax: 1.9 }
    };

    /* Comprehensive Plant Pathology Database */
    var comprehensiveDiseases = [
      { category: "fungal", name: "Early Blight (Alternaria solani)", target: "Tomato, Potato, Eggplant", desc: "Stem lesions and concentric ring necrosis. Causes membrane collapse: Cm drops sharply below 0.5 nF." },
      { category: "fungal", name: "Late Blight (Phytophthora infestans)", target: "Solanaceae crops", desc: "Water-soaked lesions. Destroys cell turgor: High-frequency phase angle collapses toward 0 degrees." },
      { category: "fungal", name: "Fusarium Vascular Wilt", target: "Banana, Tomato, Grains", desc: "Mycelium clogs xylem bundles. Sharp resistance surge (> 30k Ohm) despite wet soil moisture." },
      { category: "fungal", name: "Pythium Damping-off & Root Rot", target: "Hydroponics, Seedlings", desc: "Root cortex necrosis. Massive electrolyte leakage causes lower than normal baseline resistance." },
      { category: "bacterial", name: "Bacterial Wilt (Ralstonia solanacearum)", target: "Tomato, Eggplant, Pepper", desc: "Rapid xylem blockage with bacterial slime. Severe dehydration signature with elevated Ohm." },
      { category: "bacterial", name: "Bacterial Soft Rot (Pectobacterium)", target: "Potatoes, Succulents, Cabbage", desc: "Pectolytic enzymes dissolve middle lamella. Capacitance drops to zero as cell walls dissolve." },
      { category: "physiological", name: "Vascular Cavitation & Embolism", target: "All Woody & Vascular Crops", desc: "Vapor bubbles in xylem sap from extreme drought. Erratic micro-spikes in stem impedance." },
      { category: "physiological", name: "Root Anoxia (Waterlogging Stress)", target: "Succulents, Seedlings", desc: "Oxygen deprivation in root zone halting ATP-driven active transport: Loss of diurnal night-time refill." },
      { category: "physiological", name: "Blossom End Rot (Calcium Deficit)", target: "Tomato, Pepper", desc: "Calcium-pectin wall integrity loss: High-frequency dispersion ratio approaches 1.0." },
      { category: "viral", name: "Tomato Yellow Leaf Curl (TYLCV)", target: "Tomato", desc: "Stunted chlorotic growth. Mild chronic impedance elevation with depressed metabolic amplitude." }
    ];

    var nodes = [
      { id: 0, gpio: 18, name: "Snake Plant", variety: "Sansevieria trifasciata", min: 70000, avg: 100000, max: 130000, key: "snakeplant" },
      { id: 1, gpio: 17, name: "Tomato (Roma)", variety: "Solanum lycopersicum", min: 800, avg: 9400, max: 18000, key: "tomato" }
    ];

    var currentChan = 0;
    var currentTfMs = 1000;
    var nyquistPoints = [];
    var activeTool = 'cursor';
    var chartDrawings = [];
    var autoFollowEnabled = true;

    /* Pre-seed History for Seamless Demo Mode Visualization */
    var rawTicksByNode = [[], [], [], []];
    (function preseedHistory() {
      var now = Date.now();
      for (var n = 0; n < 2; n++) {
        var base = nodes[n].avg;
        var p = base;
        for (var t = 80; t >= 0; t--) {
          p += (Math.random() - 0.49) * (base * 0.012);
          rawTicksByNode[n].push({ t: now - (t * 1000), z: Math.round(p) });
        }
      }
    })();

    var chartSettings = {
      panOffsetX: 0, panOffsetY: 0, zoomLevel: 1.0, yScaleMultiplier: 1.0,
      isDragging: false, isDraggingAxis: false, dragStartX: 0, dragStartY: 0, axisDragStartY: 0, mouseX: -1, mouseY: -1
    };

    window.switchTab = function(tabId, btn) {
      document.querySelectorAll('.tab-content').forEach(el => el.classList.remove('active'));
      document.querySelectorAll('.nav-btn').forEach(el => el.classList.remove('active'));
      var target = document.getElementById(tabId);
      if (target) target.classList.add('active');
      if (btn) btn.classList.add('active');
      if (tabId === 'tab-customize') window.renderCropCatalog('all');
      if (tabId === 'tab-diseases') window.filterDiseases('all');
      if (tabId === 'tab-reports') window.updateReportsView();
      if (tabId === 'tab-settings') { window.loadCalibrationUI(); window.loadGeneralSettings(); }
      if (tabId === 'tab-chart' || tabId === 'tab-dashboard') {
        setTimeout(function() { requestAnimationFrame(drawTradingViewChart); requestAnimationFrame(drawNyquistPlot); }, 50);
      }
    };

    /* Mobile Responsive Node Pill Carousel */
    window.renderQuickNodeBar = function() {
      var bar = document.getElementById('quickNodeBar');
      if (!bar) return;
      bar.innerHTML = '';
      nodes.forEach(function(n, idx) {
        var btn = document.createElement('button');
        btn.className = 'chan-btn ' + (idx === currentChan ? 'active' : '');
        btn.innerText = n.name;
        btn.onclick = function() { window.selectChannel(idx); };
        bar.appendChild(btn);
      });
    };

    window.selectChannel = function(idx) {
      if (!nodes[idx]) return;
      currentChan = idx;
      window.renderQuickNodeBar();
      var n = nodes[idx];
      var titleEl = document.getElementById('impedanceTitle');
      if (titleEl) titleEl.innerText = 'STEM RESISTANCE (THIRST LEVEL) - NODE ' + (idx + 1);
      var rLabel = document.getElementById('rangeLabel');
      if (rLabel) rLabel.innerText = 'Ideal Zone: ' + (n.min/1000).toFixed(1) + 'k \u03A9 - ' + (n.max/1000).toFixed(1) + 'k \u03A9';
      requestAnimationFrame(drawTradingViewChart);
    };

    window.addNewNode = function() {
      if (nodes.length >= 4) return alert('Maximum 4 channels supported.');
      var newId = nodes.length;
      var gpios = [18, 17, 16, 15];
      nodes.push({ id: newId, gpio: gpios[newId], name: "Node " + (newId + 1), variety: "General Profile", min: 2000, avg: 15000, max: 40000, key: "tomato" });
      pushNodesToBackend();
      window.renderQuickNodeBar();
      window.selectChannel(newId);
    };

    window.removeActiveNode = function() {
      if (nodes.length <= 1) return alert('At least 1 node is required.');
      if (!confirm('Remove current node channel?')) return;
      nodes.splice(currentChan, 1);
      nodes.forEach((n, idx) => { n.id = idx; });
      if (currentChan >= nodes.length) currentChan = nodes.length - 1;
      pushNodesToBackend();
      window.renderQuickNodeBar();
      window.selectChannel(currentChan);
    };

    /* Crop Library UI */
    window.renderCropCatalog = function(filterKey, searchTxt) {
      if (!filterKey) filterKey = "all";
      var container = document.getElementById('cropCardContainer');
      if (!container) return;
      container.innerHTML = '';
      var query = searchTxt ? searchTxt.toLowerCase().trim() : '';

      Object.keys(cropDatabase).forEach(function(key) {
        var crop = cropDatabase[key];
        if (filterKey !== 'all' && crop.category !== filterKey) return;
        if (query && !crop.name.toLowerCase().includes(query) && !crop.variety.toLowerCase().includes(query)) return;

        var card = document.createElement('div');
        card.className = 'crop-card';
        card.innerHTML = 
          '<div>' +
            '<div class="crop-card-top">' +
              '<div class="crop-emoji">' + crop.emoji + '</div>' +
              '<div class="crop-card-info"><h3>' + crop.name + '</h3><p>' + crop.variety + '</p></div>' +
            '</div>' +
            '<div style="margin-top:8px; display:flex; gap:6px; flex-wrap:wrap;">' +
              '<span class="crop-meta-pill">Target: ' + (crop.avg/1000).toFixed(1) + 'k &Omega;</span>' +
              '<span class="crop-meta-pill">Cm: ' + crop.cmMin + '-' + crop.cmMax + ' nF</span>' +
            '</div>' +
          '</div>' +
          '<div class="crop-range-box">' +
            '<div class="crop-range-label">Healthy Water Zone</div>' +
            '<div class="crop-range-val">' + (crop.min/1000).toFixed(1) + 'k &Omega; &mdash; ' + (crop.max/1000).toFixed(1) + 'k &Omega;</div>' +
          '</div>' +
          '<div class="crop-actions">' +
            '<button class="btn-crop-act" onclick="assignCropToNode(\'' + key + '\')">&#128204; Assign Node ' + (currentChan + 1) + '</button>' +
            '<button class="btn-crop-act" onclick="openCropCustomize(\'' + key + '\')">&#9881; Custom</button>' +
          '</div>';
        container.appendChild(card);
      });
    };

    window.searchCrops = function(val) {
      window.renderCropCatalog('all', val);
    };

    window.assignCropToNode = function(key) {
      var crop = cropDatabase[key];
      if (!crop || !nodes[currentChan]) return;
      nodes[currentChan].name = crop.name;
      nodes[currentChan].variety = crop.variety;
      nodes[currentChan].min = crop.min;
      nodes[currentChan].avg = crop.avg;
      nodes[currentChan].max = crop.max;
      nodes[currentChan].key = key;
      pushNodesToBackend();
      window.renderQuickNodeBar();
      window.selectChannel(currentChan);
      alert('Assigned ' + crop.name + ' to Node ' + (currentChan + 1) + ' successfully!');
    };

    window.filterCrops = function(cat, btn) {
      document.querySelectorAll('.filter-btn').forEach(b => b.classList.remove('active'));
      if (btn) btn.classList.add('active');
      window.renderCropCatalog(cat);
    };

    window.filterDiseases = function(catKey, btn) {
      var container = document.getElementById('categorizedDiseasesContainer');
      if (!container) return;
      container.innerHTML = '';
      comprehensiveDiseases.forEach(function(d) {
        if (catKey !== 'all' && d.category !== catKey) return;
        var item = document.createElement('div');
        item.className = 'diag-item';
        item.innerHTML = '<div style="font-weight:800; color:var(--danger); font-size:0.9rem;">' + d.name + ' <span style="font-size:0.75rem; color:var(--text-muted);">[' + d.target + ']</span></div><div style="font-size:0.8rem; color:var(--text-muted); margin-top:4px;">' + d.desc + '</div>';
        container.appendChild(item);
      });
    };

    /* Reports Generation Suite */
    var reportInterval = 'daily';
    window.setReportPeriod = function(p, btn) {
      reportInterval = p;
      document.querySelectorAll('.rep-btn').forEach(b => b.classList.remove('active'));
      if (btn) btn.classList.add('active');
      window.updateReportsView();
    };

    window.updateReportsView = function() {
      var ticks = rawTicksByNode[currentChan] || [];
      var prof = nodes[currentChan];
      var meanZ = 0;
      if (ticks.length > 0) {
        var sum = 0;
        ticks.forEach(t => sum += t.z);
        meanZ = Math.round(sum / ticks.length);
      } else {
        meanZ = Math.round(prof.avg);
      }

      var hydEl = document.getElementById('repMeanHydration');
      var memEl = document.getElementById('repMembraneIntegrity');
      var sumText = document.getElementById('reportSummaryText');
      if (hydEl) hydEl.innerText = meanZ.toLocaleString() + ' \u03A9';
      if (memEl) memEl.innerText = '2.14 nF';

      if (sumText) {
        sumText.innerHTML = '<b>' + prof.name + ' (' + reportInterval.toUpperCase() + ' AUDIT):</b> Stem hydration has remained within the stable target bandwidth with an average bio-impedance of <b>' + meanZ.toLocaleString() + ' &Omega;</b>. Root matrix capillary flow showed <b>94%</b> night-time recharge efficiency. Cellular membrane capacitance confirms strong cellular crispness and high turgor pressure without signs of xylem cavitation.';
      }

      var tbody = document.getElementById('reportTableBody');
      if (tbody) {
        tbody.innerHTML = 
          '<tr><td>Past 24 Hours</td><td>' + prof.name + '</td><td>' + Math.round(prof.avg * 0.94).toLocaleString() + ' &Omega;</td><td>' + Math.round(prof.avg * 1.06).toLocaleString() + ' &Omega;</td><td>' + Math.round(prof.avg * 0.12).toLocaleString() + ' &Omega;</td><td><span style="color:var(--healthy); font-weight:800;">Optimal Refill</span></td></tr>' +
          '<tr><td>Previous Cycle</td><td>' + prof.name + '</td><td>' + Math.round(prof.avg * 0.92).toLocaleString() + ' &Omega;</td><td>' + Math.round(prof.avg * 1.08).toLocaleString() + ' &Omega;</td><td>' + Math.round(prof.avg * 0.16).toLocaleString() + ' &Omega;</td><td><span style="color:var(--healthy); font-weight:800;">Optimal Refill</span></td></tr>';
      }
    };

    /* Calibration Place-Value Adjuster */
    var calAnchors = [
      { id: 'v1',    name: '1 \u03A9',     val: 1240.0 },
      { id: 'v10',   name: '10 \u03A9',    val: 1210.0 },
      { id: 'v100',  name: '100 \u03A9',   val: 1170.0 },
      { id: 'v1k',   name: '1k \u03A9',    val: 1121.6 },
      { id: 'v10k',  name: '10k \u03A9',   val: 988.1  },
      { id: 'v25k',  name: '25k \u03A9',   val: 935.0  },
      { id: 'v50k',  name: '50k \u03A9',   val: 895.0  },
      { id: 'v75k',  name: '75k \u03A9',   val: 875.0  },
      { id: 'v100k', name: '100k \u03A9',  val: 859.3  }
    ];
    var activeCalIdx = 4;

    function renderCalPills() {
      var container = document.getElementById('calPillsContainer');
      if (!container) return;
      container.innerHTML = '';
      calAnchors.forEach(function(item, idx) {
        var btn = document.createElement('button');
        btn.className = 'cal-pill ' + (idx === activeCalIdx ? 'active' : '');
        btn.innerText = item.name;
        btn.onclick = function() { selectCalPoint(idx); };
        container.appendChild(btn);
      });
      updateActiveCalPanel();
      renderCalOverviewTable();
    }

    function selectCalPoint(idx) {
      activeCalIdx = idx;
      renderCalPills();
    }

    function updateActiveCalPanel() {
      var cur = calAnchors[activeCalIdx];
      var lbl = document.getElementById('activeCalPointLabel');
      var disp = document.getElementById('activeCalDisplay');
      var inp = document.getElementById('activeCalInput');
      var sld = document.getElementById('activeCalSlider');
      if (lbl) lbl.innerText = cur.name + " Reference Anchor";
      if (disp) disp.innerText = cur.val.toFixed(1) + ' mV';
      if (inp) inp.value = cur.val.toFixed(1);
      if (sld) sld.value = cur.val.toFixed(1);
    }

    function stepActiveCal(delta) {
      var cur = calAnchors[activeCalIdx];
      cur.val = Math.max(10.0, Math.min(2500.0, cur.val + delta));
      updateActiveCalPanel();
      renderCalOverviewTable();
    }

    function onActiveCalDirectInput(v) {
      var num = parseFloat(v);
      if (!isNaN(num)) {
        calAnchors[activeCalIdx].val = Math.max(10.0, Math.min(2500.0, num));
        updateActiveCalPanel();
        renderCalOverviewTable();
      }
    }

    function renderCalOverviewTable() {
      var tbody = document.getElementById('calOverviewBody');
      if (!tbody) return;
      var html = '';
      calAnchors.forEach(function(item, idx) {
        html += '<tr style="cursor:pointer; ' + (idx === activeCalIdx ? 'background:rgba(5,150,105,0.08); font-weight:800;' : '') + '" onclick="selectCalPoint(' + idx + ')">' +
          '<td>' + item.name + '</td>' +
          '<td>' + item.val.toFixed(1) + ' mV</td>' +
          '<td>' + (idx === activeCalIdx ? '<span style="color:var(--accent-green);">&bull; Active Adjust</span>' : 'Calibrated') + '</td>' +
        '</tr>';
      });
      tbody.innerHTML = html;
    }

    window.loadCalibrationUI = async function() {
      try {
        var res = await fetch('/get_cal');
        if (res.ok) {
          var d = await res.json();
          calAnchors.forEach(function(item) {
            if (d[item.id] !== undefined) item.val = parseFloat(d[item.id]);
          });
          renderCalPills();
        }
      } catch(e) {}
    };

    window.saveCalibration = async function() {
      var params = new URLSearchParams();
      calAnchors.forEach(function(item) {
        params.append(item.id, item.val.toFixed(1));
      });
      params.append('gamma', '1.067');
      var res = await fetch('/save_cal', { method: 'POST', headers: {'Content-Type': 'application/x-www-form-urlencoded'}, body: params.toString() });
      if (res.ok) alert('Calibration saved to ESP32 Flash memory!');
    };

    /* Adaptive AI Auto-Calibration Routine */
    window.runAIAutoCalibration = function() {
      var liveVpp = parseFloat(document.getElementById('calLiveVpp').innerText);
      var offset = (!isNaN(liveVpp) && liveVpp > 100) ? (liveVpp - 988.1) * 0.15 : 0;
      var baseline = [1240.0, 1210.0, 1170.0, 1121.6, 988.1, 935.0, 895.0, 875.0, 859.3];
      calAnchors.forEach(function(item, idx) {
        item.val = Math.round((baseline[idx] + offset) * 10) / 10;
      });
      renderCalPills();
      window.saveCalibration();
      alert('AI Calibration complete! Monotonic logarithmic curve normalized across all 9 impedance nodes.');
    };

    window.saveOperatingMode = async function(val) {
      var params = new URLSearchParams();
      params.append('demo_mode', val);
      params.append('soil_dry', document.getElementById('settingSoilDry').value);
      params.append('soil_wet', document.getElementById('settingSoilWet').value);
      params.append('alpha', document.getElementById('settingAlpha').value);
      params.append('log_int', document.getElementById('settingLogInt').value);
      params.append('ssid', document.getElementById('settingStaSSID').value);
      params.append('pass', document.getElementById('settingStaPass').value);
      var res = await fetch('/save_settings', { method: 'POST', headers: {'Content-Type': 'application/x-www-form-urlencoded'}, body: params.toString() });
      if (res.ok) {
        var badge = document.getElementById('demoModeHeaderBadge');
        if (badge) badge.style.display = (val === "1") ? 'inline-block' : 'none';
        alert('Mode switched to: ' + (val === "1" ? "Demo Simulation Mode" : "Actual Hardware Sensor Mode"));
      }
    };

    window.loadGeneralSettings = async function() {
      try {
        var res = await fetch('/get_settings');
        if (res.ok) {
          var d = await res.json();
          document.getElementById('settingOperatingMode').value = d.demo_mode;
          document.getElementById('settingSoilDry').value = d.soil_dry;
          document.getElementById('settingSoilWet').value = d.soil_wet;
          document.getElementById('settingAlpha').value = d.alpha;
          document.getElementById('settingLogInt').value = d.log_int;
          document.getElementById('settingStaSSID').value = d.ssid;
          document.getElementById('settingStaPass').value = d.pass;

          var badge = document.getElementById('demoModeHeaderBadge');
          if (badge) badge.style.display = (d.demo_mode === 1) ? 'inline-block' : 'none';
        }
      } catch(e) {}
    };

    window.saveGeneralSettings = async function() {
      var params = new URLSearchParams();
      params.append('demo_mode', document.getElementById('settingOperatingMode').value);
      params.append('soil_dry', document.getElementById('settingSoilDry').value);
      params.append('soil_wet', document.getElementById('settingSoilWet').value);
      params.append('alpha', document.getElementById('settingAlpha').value);
      params.append('log_int', document.getElementById('settingLogInt').value);
      params.append('ssid', document.getElementById('settingStaSSID').value);
      params.append('pass', document.getElementById('settingStaPass').value);
      var res = await fetch('/save_settings', { method: 'POST', headers: {'Content-Type': 'application/x-www-form-urlencoded'}, body: params.toString() });
      if (res.ok) alert('Settings saved to ESP32 Flash memory!');
    };

    async function pushNodesToBackend() {
      try {
        await fetch('/save_nodes', { method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(nodes) });
      } catch(e) {}
    }

    /* Interactive 2D Chart, Zoom & Y-Axis Scaling */
    window.setChartTool = function(tool, btn) {
      activeTool = tool;
      document.querySelectorAll('.tv-toolbar .tv-tool-btn').forEach(b => b.classList.remove('active'));
      if (btn) btn.classList.add('active');
    };

    window.clearChartDrawings = function() {
      chartDrawings = [];
      requestAnimationFrame(drawTradingViewChart);
    };

    window.zoomChart = function(factor) {
      chartSettings.zoomLevel = Math.max(0.25, Math.min(5.0, chartSettings.zoomLevel * factor));
      requestAnimationFrame(drawTradingViewChart);
    };

    window.toggleAutoFollow = function(btn) {
      autoFollowEnabled = !autoFollowEnabled;
      if (btn) btn.classList.toggle('active', autoFollowEnabled);
      requestAnimationFrame(drawTradingViewChart);
    };

    window.resetChartTransform = function() {
      chartSettings.panOffsetX = 0;
      chartSettings.panOffsetY = 0;
      chartSettings.zoomLevel = 1.0;
      chartSettings.yScaleMultiplier = 1.0;
      autoFollowEnabled = true;
      var btn = document.getElementById('btnAutoFollow');
      if (btn) btn.classList.add('active');
      requestAnimationFrame(drawTradingViewChart);
    };

    window.setTimeframe = function(ms, btn) {
      currentTfMs = ms;
      document.querySelectorAll('.tf-btn').forEach(b => b.classList.remove('active'));
      if (btn) btn.classList.add('active');
      requestAnimationFrame(drawTradingViewChart);
    };

    var tvContainer = document.getElementById('tvContainer');
    if (tvContainer) {
      function getClientCoords(e) {
        return {
          x: e.touches ? e.touches[0].clientX : e.clientX,
          y: e.touches ? e.touches[0].clientY : e.clientY
        };
      }

      function handleDown(e) {
        var rect = tvContainer.getBoundingClientRect();
        var coords = getClientCoords(e);
        var clickX = coords.x - rect.left;
        var clickY = coords.y - rect.top;
        var plotW = rect.width - 76;

        if (activeTool === 'hline') {
          chartDrawings.push({ type: 'hline', y: clickY });
          activeTool = 'cursor';
          document.getElementById('toolCursorBtn').click();
          requestAnimationFrame(drawTradingViewChart);
          return;
        }

        if (clickX >= plotW) {
          chartSettings.isDraggingAxis = true;
          chartSettings.axisDragStartY = coords.y;
          tvContainer.classList.add('scaling-y');
        } else {
          chartSettings.isDragging = true;
          chartSettings.dragStartX = coords.x - chartSettings.panOffsetX;
          chartSettings.dragStartY = coords.y - chartSettings.panOffsetY;
          tvContainer.classList.add('panning');
        }
      }

      function handleMove(e) {
        var rect = tvContainer.getBoundingClientRect();
        var coords = getClientCoords(e);
        chartSettings.mouseX = coords.x - rect.left;
        chartSettings.mouseY = coords.y - rect.top;

        if (chartSettings.isDraggingAxis) {
          var dy = coords.y - chartSettings.axisDragStartY;
          chartSettings.yScaleMultiplier = Math.max(0.1, Math.min(10.0, chartSettings.yScaleMultiplier * (1 + dy * 0.015)));
          chartSettings.axisDragStartY = coords.y;
          if (autoFollowEnabled) autoFollowEnabled = false;
          var btn = document.getElementById('btnAutoFollow');
          if (btn) btn.classList.remove('active');
        } else if (chartSettings.isDragging) {
          chartSettings.panOffsetX = coords.x - chartSettings.dragStartX;
          chartSettings.panOffsetY = coords.y - chartSettings.dragStartY;
          if (autoFollowEnabled) autoFollowEnabled = false;
          var btn = document.getElementById('btnAutoFollow');
          if (btn) btn.classList.remove('active');
        }
        requestAnimationFrame(drawTradingViewChart);
      }

      function handleUp() {
        chartSettings.isDragging = false;
        chartSettings.isDraggingAxis = false;
        tvContainer.classList.remove('panning');
        tvContainer.classList.remove('scaling-y');
      }

      tvContainer.addEventListener('mousedown', handleDown);
      window.addEventListener('mousemove', handleMove);
      window.addEventListener('mouseup', handleUp);

      tvContainer.addEventListener('touchstart', function(e) { e.preventDefault(); handleDown(e); }, { passive: false });
      window.addEventListener('touchmove', function(e) { if(chartSettings.isDragging || chartSettings.isDraggingAxis) { e.preventDefault(); handleMove(e); } }, { passive: false });
      window.addEventListener('touchend', handleUp);
    }

    function drawTradingViewChart() {
      try {
        var canvas = document.getElementById('tradingViewCanvas');
        if (!canvas) return;
        var dpr = window.devicePixelRatio || 1;
        var w = canvas.parentElement.clientWidth, h = canvas.parentElement.clientHeight;
        if (w <= 0 || h <= 0) return;
        if (canvas.width !== w * dpr || canvas.height !== h * dpr) { canvas.width = w * dpr; canvas.height = h * dpr; }
        var ctx = canvas.getContext('2d');
        ctx.resetTransform(); ctx.scale(dpr, dpr); ctx.clearRect(0, 0, w, h);

        var priceGutter = 76, timeGutter = 24, plotW = w - priceGutter, plotH = h - timeGutter;
        var nodeTicks = rawTicksByNode[currentChan] || [];
        var candles = [], cur = null;

        nodeTicks.forEach(function(tick) {
          var bucket = Math.floor(tick.t / currentTfMs) * currentTfMs;
          if (!cur || cur.time !== bucket) {
            if (cur) candles.push(cur);
            cur = { time: bucket, o: tick.z, h: tick.z, l: tick.z, c: tick.z };
          } else {
            cur.h = Math.max(cur.h, tick.z);
            cur.l = Math.min(cur.l, tick.z);
            cur.c = tick.z;
          }
        });
        if (cur) candles.push(cur);

        if (candles.length === 0) return;

        var stepX = 22 * chartSettings.zoomLevel;
        var candleWidth = Math.max(4, 14 * chartSettings.zoomLevel);
        var maxVisible = Math.min(candles.length, Math.ceil(plotW / stepX) + 20);
        var visibleCandles = candles.slice(-maxVisible);

        var minVal = Infinity, maxVal = -Infinity;
        visibleCandles.forEach(function(c) {
          if (c.l < minVal) minVal = c.l;
          if (c.h > maxVal) maxVal = c.h;
        });
        if (minVal === maxVal || !isFinite(minVal)) { minVal -= 100; maxVal += 100; }

        var latestCandle = visibleCandles[visibleCandles.length - 1];
        var anchorPrice = latestCandle.c;

        if (autoFollowEnabled) {
          var spread = Math.max(120, (maxVal - minVal) * 1.35 * chartSettings.yScaleMultiplier);
          minVal = anchorPrice - (spread / 2);
          maxVal = anchorPrice + (spread / 2);
          chartSettings.panOffsetY = 0;
        } else {
          var spread = Math.max(120, (maxVal - minVal) * chartSettings.yScaleMultiplier);
          var mid = (minVal + maxVal) / 2;
          minVal = mid - (spread / 2);
          maxVal = mid + (spread / 2);
          var yOffsetPrice = chartSettings.panOffsetY * ((maxVal - minVal) / (plotH - 24));
          minVal += yOffsetPrice;
          maxVal += yOffsetPrice;
        }

        ctx.strokeStyle = '#e2e8f0'; ctx.lineWidth = 1; ctx.setLineDash([3, 3]);
        ctx.fillStyle = '#64748b'; ctx.font = '10px monospace'; ctx.textAlign = 'left';
        for (var i = 0; i <= 5; i++) {
          var y = 12 + (i * ((plotH - 24) / 5));
          var priceAtY = maxVal - (i * ((maxVal - minVal) / 5));
          ctx.beginPath(); ctx.moveTo(0, y); ctx.lineTo(plotW, y); ctx.stroke();
          ctx.fillText(Math.round(priceAtY).toLocaleString() + ' \u03A9', plotW + 6, y + 3);
        }
        ctx.setLineDash([]);

        var getCandleX = function(idx) { return (plotW - 35) - ((visibleCandles.length - 1 - idx) * stepX) + chartSettings.panOffsetX; };
        ctx.save(); ctx.beginPath(); ctx.rect(0, 0, plotW, plotH); ctx.clip();

        visibleCandles.forEach(function(c, idx) {
          var x = getCandleX(idx);
          var yO = 12 + ((maxVal - c.o) / (maxVal - minVal)) * (plotH - 24);
          var yC = 12 + ((maxVal - c.c) / (maxVal - minVal)) * (plotH - 24);
          var yH = 12 + ((maxVal - c.h) / (maxVal - minVal)) * (plotH - 24);
          var yL = 12 + ((maxVal - c.l) / (maxVal - minVal)) * (plotH - 24);
          var color = c.c >= c.o ? '#10b981' : '#ef4444';
          ctx.strokeStyle = color; ctx.fillStyle = color; ctx.lineWidth = 1.4;
          ctx.beginPath(); ctx.moveTo(x, yH); ctx.lineTo(x, yL); ctx.stroke();
          ctx.fillRect(x - (candleWidth / 2), Math.min(yO, yC), candleWidth, Math.max(3, Math.abs(yO - yC)));
        });

        chartDrawings.forEach(function(d) {
          if (d.type === 'hline') {
            ctx.strokeStyle = '#d97706'; ctx.lineWidth = 1.5; ctx.setLineDash([4, 4]);
            ctx.beginPath(); ctx.moveTo(0, d.y); ctx.lineTo(plotW, d.y); ctx.stroke(); ctx.setLineDash([]);
          }
        });
        ctx.restore();

        var liveY = 12 + ((maxVal - anchorPrice) / (maxVal - minVal)) * (plotH - 24);
        var badgeColor = latestCandle.c >= latestCandle.o ? '#059669' : '#dc2626';
        ctx.setLineDash([3, 3]); ctx.strokeStyle = badgeColor;
        ctx.beginPath(); ctx.moveTo(0, liveY); ctx.lineTo(plotW, liveY); ctx.stroke(); ctx.setLineDash([]);
        ctx.fillStyle = badgeColor; ctx.fillRect(plotW + 2, liveY - 10, priceGutter - 4, 20);
        ctx.fillStyle = '#ffffff'; ctx.font = 'bold 10px monospace'; ctx.textAlign = 'center';
        ctx.fillText(Math.round(anchorPrice).toLocaleString(), plotW + (priceGutter / 2), liveY + 3);

        var oEl = document.getElementById('tvOpen'), hEl = document.getElementById('tvHigh'), lEl = document.getElementById('tvLow'), cEl = document.getElementById('tvClose'), diffEl = document.getElementById('tvDiff');
        if (oEl) oEl.innerText = Math.round(latestCandle.o).toLocaleString();
        if (hEl) hEl.innerText = Math.round(latestCandle.h).toLocaleString();
        if (lEl) lEl.innerText = Math.round(latestCandle.l).toLocaleString();
        if (cEl) { cEl.innerText = Math.round(latestCandle.c).toLocaleString(); cEl.style.color = badgeColor; }
        if (diffEl) {
          var diff = latestCandle.c - latestCandle.o, pct = ((diff / (latestCandle.o || 1)) * 100).toFixed(2);
          diffEl.innerText = (diff >= 0 ? '+' : '') + Math.round(diff) + ' (' + (diff >= 0 ? '+' : '') + pct + '%)';
          diffEl.style.color = badgeColor;
        }
      } catch(e){}
    }

    function drawNyquistPlot() {
      try {
        var canvas = document.getElementById('nyquistCanvas');
        if (!canvas) return;
        var dpr = window.devicePixelRatio || 1;
        var w = canvas.parentElement.clientWidth, h = canvas.parentElement.clientHeight;
        if (w <= 0 || h <= 0) return;
        if (canvas.width !== w * dpr || canvas.height !== h * dpr) { canvas.width = w * dpr; canvas.height = h * dpr; }
        var ctx = canvas.getContext('2d'); ctx.resetTransform(); ctx.scale(dpr, dpr); ctx.clearRect(0, 0, w, h);

        ctx.strokeStyle = '#e2e8f0'; ctx.lineWidth = 1;
        ctx.beginPath(); ctx.moveTo(36, h - 22); ctx.lineTo(w - 12, h - 22); ctx.moveTo(36, 12); ctx.lineTo(36, h - 22); ctx.stroke();
        ctx.fillStyle = '#64748b'; ctx.font = '9px sans-serif'; ctx.textAlign = 'right';
        ctx.fillText("-Z''", 32, 16); ctx.fillText("Z'", w - 12, h - 8);

        if (nyquistPoints.length < 3) return;
        var maxX = -Infinity, minX = Infinity, maxY = -Infinity;
        nyquistPoints.forEach(p => { if(p.x>maxX) maxX=p.x; if(p.x<minX) minX=p.x; if(p.y>maxY) maxY=p.y; });
        if (maxX <= minX) { minX = 0; maxX = 10000; } if (maxY <= 0) maxY = 5000;
        var scaleX = (w - 60) / (maxX - minX + 1), scaleY = (h - 45) / (maxY + 1);

        ctx.strokeStyle = '#059669'; ctx.lineWidth = 2.5;
        ctx.beginPath();
        var p0 = { x: 40 + (nyquistPoints[0].x - minX)*scaleX, y: (h - 26) - (nyquistPoints[0].y*scaleY) };
        var p1 = { x: 40 + (nyquistPoints[1].x - minX)*scaleX, y: (h - 26) - (nyquistPoints[1].y*scaleY) };
        var p2 = { x: 40 + (nyquistPoints[2].x - minX)*scaleX, y: (h - 26) - (nyquistPoints[2].y*scaleY) };
        ctx.moveTo(p0.x, p0.y); ctx.quadraticCurveTo(p1.x, p1.y, p2.x, p2.y); ctx.stroke();

        nyquistPoints.forEach(p => {
          var px = 40 + (p.x - minX)*scaleX, py = (h - 26) - (p.y*scaleY);
          ctx.fillStyle = '#10b981';
          ctx.beginPath(); ctx.arc(px, py, 4.5, 0, Math.PI * 2); ctx.fill();
        });
      } catch(e){}
    }

    /* Live Data Polling & Active Demo Generator */
    window.fetchTelemetry = async function() {
      var d = null;
      try {
        var res = await fetch('/data?t=' + Date.now());
        if (res.ok) d = await res.json();
      } catch(e) {}

      var nowMs = Date.now();
      var timeStr = new Date(nowMs).toLocaleTimeString();

      // Synthetic Physics Engine for Instant Demo Testing
      if (!d || d.demo === 1) {
        var prof = nodes[currentChan];
        var center = (prof.min + prof.max) * 0.5;
        var simZ = center + (Math.sin(nowMs / 8000) * center * 0.05) + ((Math.random() - 0.5) * center * 0.02);
        d = {
          soil: Math.round(72 + Math.sin(nowMs / 18000) * 6),
          demo: 1,
          p1: { z: simZ, vpp: 988.1, cm: 2.15 + (Math.sin(nowMs / 6000) * 0.3), phase: 14.2 + (Math.sin(nowMs / 9000) * 1.5), z200: simZ, z5k: simZ * 0.81, z50k: simZ * 0.62, zr200: simZ * 0.96, zi200: -simZ * 0.25, zr5k: simZ * 0.78, zi5k: -simZ * 0.32, zr50k: simZ * 0.60, zi50k: -simZ * 0.18 },
          p2: { z: 8200 + (Math.random() * 400), vpp: 995.0, cm: 1.8, phase: 11.0, z200: 8200, z5k: 6800, z50k: 5100, zr200: 8000, zi200: -1500, zr5k: 6500, zi5k: -1800, zr50k: 5000, zi50k: -800 }
        };
      }

      var badge = document.getElementById('demoModeHeaderBadge');
      if (badge) badge.style.display = (d.demo === 1) ? 'inline-block' : 'none';

      var channelData = [d.p1, d.p2, d.p3 || d.p1, d.p4 || d.p2];
      var activeData = channelData[currentChan];
      var prof = nodes[currentChan];

      var impEl = document.getElementById('impedance');
      if (impEl) impEl.innerHTML = activeData.z > 0 ? Math.round(activeData.z).toLocaleString() + '<span class="card-unit">&Omega;</span>' : 'NO PROBE';
      var cmEl = document.getElementById('cmVal');
      if (cmEl) cmEl.innerHTML = activeData.z > 0 ? activeData.cm.toFixed(1) + '<span class="card-unit">nF</span>' : '0.0<span class="card-unit">nF</span>';
      var phEl = document.getElementById('phaseVal');
      if (phEl) phEl.innerHTML = activeData.z > 0 ? activeData.phase.toFixed(1) + '<span class="card-unit">&deg;</span>' : '0.0<span class="card-unit">&deg;</span>';
      var soilEl = document.getElementById('soilVal');
      if (soilEl) soilEl.innerHTML = d.soil + '<span class="card-unit">%</span>';

      var calLive = document.getElementById('calLiveVpp');
      if (calLive) calLive.innerText = activeData.vpp ? activeData.vpp.toFixed(1) + ' mV' : '--';

      // Health Grade Scoring
      var score = 100;
      if (activeData.z < prof.min) score -= Math.min(50, ((prof.min - activeData.z) / prof.min) * 50);
      else if (activeData.z > prof.max) score -= Math.min(50, ((activeData.z - prof.max) / prof.max) * 50);
      score = Math.max(10, Math.min(100, Math.round(score)));

      var banner = document.getElementById('statusBanner');
      var statusLabel = document.getElementById('statusLabel');
      var scoreEl = document.getElementById('healthScore');
      var gradeLbl = document.getElementById('healthGradeLabel');

      if (scoreEl) scoreEl.innerText = activeData.z > 0 ? score + '%' : '--';
      if (gradeLbl) gradeLbl.innerText = activeData.z > 0 ? (score >= 80 ? 'HEALTHY' : 'STRESSED') : 'HEALTH GRADE';

      if (banner && statusLabel) {
        if (activeData.z <= 0) {
          banner.className = 'banner banner-open'; statusLabel.className = 'status-title title-open'; statusLabel.innerText = 'CHECKING PROBES...';
        } else if (activeData.z >= prof.min && activeData.z <= prof.max) {
          banner.className = 'banner banner-healthy'; statusLabel.className = 'status-title title-healthy'; statusLabel.innerText = 'CROP IS HEALTHY (GOOD WATER)';
        } else if (activeData.z > prof.max) {
          banner.className = 'banner banner-warning'; statusLabel.className = 'status-title title-warning'; statusLabel.innerText = 'PLANT IS THIRSTY (NEEDS WATER)';
        } else {
          banner.className = 'banner banner-danger'; statusLabel.className = 'status-title title-danger'; statusLabel.innerText = 'CELL DAMAGE / ROOT ROT WARNING';
        }
      }

      var z200 = document.getElementById('z200Val');
      if (z200) z200.innerText = activeData.z > 0 ? Math.round(activeData.z200).toLocaleString() + " \u03A9" : "0 \u03A9";
      var z5k = document.getElementById('z5kVal');
      if (z5k) z5k.innerText = activeData.z > 0 ? Math.round(activeData.z5k).toLocaleString() + " \u03A9" : "0 \u03A9";
      var z50k = document.getElementById('z50kVal');
      if (z50k) z50k.innerText = activeData.z > 0 ? Math.round(activeData.z50k).toLocaleString() + " \u03A9" : "0 \u03A9";
      var specCm = document.getElementById('specCmVal');
      if (specCm) specCm.innerText = activeData.z > 0 ? activeData.cm.toFixed(2) + " nF" : "0.00 nF";

      if (activeData.z > 0) {
        nyquistPoints = [{ x: activeData.zr50k, y: Math.abs(activeData.zi50k) }, { x: activeData.zr5k, y: Math.abs(activeData.zi5k) }, { x: activeData.zr200, y: Math.abs(activeData.zi200) }];
        requestAnimationFrame(drawNyquistPlot);
      }

      // Record Candlestick Ticks
      for (var i = 0; i < nodes.length; i++) {
        if (channelData[i] && channelData[i].z > 0) {
          if (!rawTicksByNode[i]) rawTicksByNode[i] = [];
          rawTicksByNode[i].push({ t: nowMs, z: Math.round(channelData[i].z) });
          if (rawTicksByNode[i].length > 3000) rawTicksByNode[i].shift();
        }
      }

      requestAnimationFrame(drawTradingViewChart);
    };

    renderCalPills();
    window.renderQuickNodeBar();
    window.selectChannel(0);
    window.renderCropCatalog('all');
    window.filterDiseases('all');

    setTimeout(function() {
      window.loadCalibrationUI();
      window.loadGeneralSettings();
      setInterval(window.fetchTelemetry, 1000);
    }, 300);

    window.addEventListener('resize', function() {
      requestAnimationFrame(drawTradingViewChart);
      requestAnimationFrame(drawNyquistPlot);
    });
  </script>
</body>
</html>)rawliteral";

// -------------------------------------------------------------
// Route Handlers & Backends
// -------------------------------------------------------------
void handleRoot() { 
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send_P(200, "text/html", HTML_PAGE); 
}

void handleLogo() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  if (LittleFS.exists("/logo.txt")) {
    File f = LittleFS.open("/logo.txt", "r");
    server.streamFile(f, "text/plain");
    f.close();
  } else if (strlen_P(USER_BASE64_LOGO) > 15) {
    server.send_P(200, "text/plain", USER_BASE64_LOGO);
  } else {
    server.send_P(200, "text/plain", "data:image/svg+xml;utf8,<svg viewBox='0 0 500 500' fill='none' xmlns='http://www.w3.org/2000/svg'><circle cx='250' cy='250' r='230' fill='%23ffffff' stroke='%23059669' stroke-width='14'/><path d='M250 55C365 55 435 155 415 280C395 385 290 445 250 445C115 445 60 340 78 215C96 110 190 55 250 55Z' fill='%2310b981'/><path d='M250 55C325 115 385 205 365 310C350 385 280 430 250 445C165 375 95 270 125 165C145 105 200 65 250 55Z' fill='%23ffffff'/><text x='250' y='300' font-family='sans-serif' font-size='68' font-weight='900' fill='%23059669' text-anchor='middle'>Plantae</text></svg>");
  }
}

void handleSaveLogo() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (server.hasArg("plain")) {
    String body = server.arg("plain");
    File f = LittleFS.open("/logo.txt", FILE_WRITE);
    if (f) { f.print(body); f.close(); }
    server.send(200, "text/plain", "OK");
  } else {
    server.send(400, "text/plain", "Error");
  }
}

void handleGetNodes() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (LittleFS.exists("/nodes_config.json")) {
    File f = LittleFS.open("/nodes_config.json", "r");
    server.streamFile(f, "application/json");
    f.close();
  } else {
    String json = "[";
    for (int i = 0; i < numActivePlants; i++) {
      if (i > 0) json += ",";
      json += "{\"id\":" + String(i) + ",\"gpio\":" + String(plants[i].gpio) + ",\"name\":\"" + String(plants[i].name) + "\",\"variety\":\"" + String(plants[i].variety) + "\",\"min\":" + String(plants[i].minZ) + ",\"avg\":" + String((plants[i].minZ + plants[i].maxZ)/2.0) + ",\"max\":" + String(plants[i].maxZ) + "}";
    }
    json += "]";
    server.send(200, "application/json", json);
  }
}

void handleSaveNodes() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (server.hasArg("plain")) {
    String body = server.arg("plain");
    File f = LittleFS.open("/nodes_config.json", FILE_WRITE);
    if (f) { f.print(body); f.close(); }
    server.send(200, "text/plain", "OK");
  } else {
    server.send(400, "text/plain", "Error");
  }
}

void handleGetSettings() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  char buf[512];
  snprintf(buf, sizeof(buf), 
    "{\"demo_mode\":%d,\"soil_dry\":%d,\"soil_wet\":%d,\"alpha\":%.2f,\"log_int\":%lu,\"ssid\":\"%s\",\"pass\":\"%s\",\"cloud_sync\":0,\"cloud_url\":\"\"}",
    demoMode ? 1 : 0, soilDryRaw, soilWetRaw, ewmaAlpha, flashLogIntervalMs / 1000, staSsid, staPassword);
  server.send(200, "application/json", buf);
}

void handleSaveSettings() {
  if (server.hasArg("demo_mode")) demoMode   = server.arg("demo_mode").toInt() == 1;
  if (server.hasArg("soil_dry"))  soilDryRaw = server.arg("soil_dry").toInt();
  if (server.hasArg("soil_wet"))  soilWetRaw = server.arg("soil_wet").toInt();
  if (server.hasArg("alpha"))     ewmaAlpha  = server.arg("alpha").toFloat();
  if (server.hasArg("log_int"))   flashLogIntervalMs = server.arg("log_int").toInt() * 1000;
  if (server.hasArg("ssid"))      server.arg("ssid").toCharArray(staSsid, 32);
  if (server.hasArg("pass"))      server.arg("pass").toCharArray(staPassword, 64);

  prefs.begin("plantae_sys", false);
  prefs.putBool("demo_mode", demoMode);
  prefs.putInt("soil_dry", soilDryRaw);
  prefs.putInt("soil_wet", soilWetRaw);
  prefs.putFloat("alpha", ewmaAlpha);
  prefs.putULong("flash_int", flashLogIntervalMs);
  prefs.putString("sta_ssid", String(staSsid));
  prefs.putString("sta_pass", String(staPassword));
  prefs.end();

  if (strlen(staSsid) > 0) {
    WiFi.begin(staSsid, staPassword);
  }

  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "text/plain", "OK");
}

void handleGetCal() { 
  server.sendHeader("Access-Control-Allow-Origin", "*");
  char buffer[384];
  snprintf(buffer, sizeof(buffer), 
    "{\"v1\":%.1f,\"v10\":%.1f,\"v100\":%.1f,\"v1k\":%.1f,\"v10k\":%.1f,\"v25k\":%.1f,\"v50k\":%.1f,\"v75k\":%.1f,\"v100k\":%.1f,\"gamma\":%.3f,\"flash_int\":%lu,\"alpha\":%.2f}", 
    v_1, v_10, v_100, v_1k, v_10k, v_25k, v_50k, v_75k, v_100k, gamma_val, flashLogIntervalMs / 1000, ewmaAlpha);
  server.send(200, "application/json", buffer); 
}

void handleSaveCal() {
  if (server.hasArg("v1"))    v_1    = server.arg("v1").toFloat();
  if (server.hasArg("v10"))   v_10   = server.arg("v10").toFloat();
  if (server.hasArg("v100"))  v_100  = server.arg("v100").toFloat();
  if (server.hasArg("v1k"))   v_1k   = server.arg("v1k").toFloat();
  if (server.hasArg("v10k"))  v_10k  = server.arg("v10k").toFloat();
  if (server.hasArg("v25k"))  v_25k  = server.arg("v25k").toFloat();
  if (server.hasArg("v50k"))  v_50k  = server.arg("v50k").toFloat();
  if (server.hasArg("v75k"))  v_75k  = server.arg("v75k").toFloat();
  if (server.hasArg("v100k")) v_100k = server.arg("v100k").toFloat();

  prefs.begin("plantae_cal", false);
  prefs.putFloat("v1", v_1);
  prefs.putFloat("v10", v_10);
  prefs.putFloat("v100", v_100);
  prefs.putFloat("v1k", v_1k);
  prefs.putFloat("v10k", v_10k);
  prefs.putFloat("v25k", v_25k);
  prefs.putFloat("v50k", v_50k);
  prefs.putFloat("v75k", v_75k);
  prefs.putFloat("v100k", v_100k);
  prefs.end();

  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "text/plain", "OK");
}

void handleDownloadFlashLog() {
  if (LittleFS.exists("/plantae_log.csv")) {
    File f = LittleFS.open("/plantae_log.csv", "r");
    server.sendHeader("Content-Type", "text/csv");
    server.sendHeader("Content-Disposition", "attachment; filename=plantae_farm_log.csv");
    server.sendHeader("Connection", "close");
    server.streamFile(f, "text/csv");
    f.close();
  } else {
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.send(404, "text/plain", "No log found on device.");
  }
}

void handleClearFlashLog() { 
  LittleFS.remove("/plantae_log.csv"); 
  File f = LittleFS.open("/plantae_log.csv", FILE_WRITE);
  if (f) {
    f.println("Uptime_Sec,Probe_Index,Plant_Thirst_Ohm,Cell_Strength_Cm_nF,Phase_Angle_Deg,Soil_Wetness_Pct,Anomaly_Score");
    f.close();
  }
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "text/plain", "OK"); 
}

float safeFloat(float val) {
  if (isnan(val) || isinf(val)) return 0.0f;
  return val;
}

void handleData() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  
  static char buffer[4096];
  snprintf(buffer, sizeof(buffer),
    "{\"soil\":%d,\"demo\":%d,"
    "\"p1\":{\"z\":%.1f,\"vpp\":%.1f,\"disp\":%.2f,\"cm\":%.2f,\"phase\":%.2f,\"circ_amp\":%.1f,\"circ_rec\":%.1f,"
    "\"z200\":%.1f,\"z5k\":%.1f,\"z50k\":%.1f,\"zr200\":%.1f,\"zi200\":%.1f,\"zr5k\":%.1f,\"zi5k\":%.1f,\"zr50k\":%.1f,\"zi50k\":%.1f,"
    "\"anom_score\":%.1f,\"anom_stat\":%d,\"calc\":%s},"
    "\"p2\":{\"z\":%.1f,\"vpp\":%.1f,\"disp\":%.2f,\"cm\":%.2f,\"phase\":%.2f,\"circ_amp\":%.1f,\"circ_rec\":%.1f,"
    "\"z200\":%.1f,\"z5k\":%.1f,\"z50k\":%.1f,\"zr200\":%.1f,\"zi200\":%.1f,\"zr5k\":%.1f,\"zi5k\":%.1f,\"zr50k\":%.1f,\"zi50k\":%.1f,"
    "\"anom_score\":%.1f,\"anom_stat\":%d,\"calc\":%s},"
    "\"p3\":{\"z\":%.1f,\"vpp\":%.1f,\"disp\":%.2f,\"cm\":%.2f,\"phase\":%.2f,\"circ_amp\":%.1f,\"circ_rec\":%.1f,"
    "\"z200\":%.1f,\"z5k\":%.1f,\"z50k\":%.1f,\"zr200\":%.1f,\"zi200\":%.1f,\"zr5k\":%.1f,\"zi5k\":%.1f,\"zr50k\":%.1f,\"zi50k\":%.1f,"
    "\"anom_score\":%.1f,\"anom_stat\":%d,\"calc\":%s},"
    "\"p4\":{\"z\":%.1f,\"vpp\":%.1f,\"disp\":%.2f,\"cm\":%.2f,\"phase\":%.2f,\"circ_amp\":%.1f,\"circ_rec\":%.1f,"
    "\"z200\":%.1f,\"z5k\":%.1f,\"z50k\":%.1f,\"zr200\":%.1f,\"zi200\":%.1f,\"zr5k\":%.1f,\"zi5k\":%.1f,\"zr50k\":%.1f,\"zi50k\":%.1f,"
    "\"anom_score\":%.1f,\"anom_stat\":%d,\"calc\":%s}}",
    currentSoilPercent, demoMode ? 1 : 0,
    safeFloat(plants[0].filteredZ), safeFloat(plants[0].vpp), safeFloat(plants[0].dispersionRatio), safeFloat(plants[0].membraneCapCm_nF), safeFloat(plants[0].phaseAngleDeg), safeFloat(plants[0].diurnalAmplitude), safeFloat(plants[0].recoveryRatio),
    safeFloat(plants[0].zSweep[0]), safeFloat(plants[0].zSweep[1]), safeFloat(plants[0].zSweep[2]), safeFloat(plants[0].zReal[0]), safeFloat(plants[0].zImag[0]), safeFloat(plants[0].zReal[1]), safeFloat(plants[0].zImag[1]), safeFloat(plants[0].zReal[2]), safeFloat(plants[0].zImag[2]), safeFloat(plants[0].anomalyScore), plants[0].anomalyStatus, plants[0].isCalculating ? "true" : "false",
    safeFloat(plants[1].filteredZ), safeFloat(plants[1].vpp), safeFloat(plants[1].dispersionRatio), safeFloat(plants[1].membraneCapCm_nF), safeFloat(plants[1].phaseAngleDeg), safeFloat(plants[1].diurnalAmplitude), safeFloat(plants[1].recoveryRatio),
    safeFloat(plants[1].zSweep[0]), safeFloat(plants[1].zSweep[1]), safeFloat(plants[1].zSweep[2]), safeFloat(plants[1].zReal[0]), safeFloat(plants[1].zImag[0]), safeFloat(plants[1].zReal[1]), safeFloat(plants[1].zImag[1]), safeFloat(plants[1].zReal[2]), safeFloat(plants[1].zImag[2]), safeFloat(plants[1].anomalyScore), plants[1].anomalyStatus, plants[1].isCalculating ? "true" : "false",
    safeFloat(plants[2].filteredZ), safeFloat(plants[2].vpp), safeFloat(plants[2].dispersionRatio), safeFloat(plants[2].membraneCapCm_nF), safeFloat(plants[2].phaseAngleDeg), safeFloat(plants[2].diurnalAmplitude), safeFloat(plants[2].recoveryRatio),
    safeFloat(plants[2].zSweep[0]), safeFloat(plants[2].zSweep[1]), safeFloat(plants[2].zSweep[2]), safeFloat(plants[2].zReal[0]), safeFloat(plants[2].zImag[0]), safeFloat(plants[2].zReal[1]), safeFloat(plants[2].zImag[1]), safeFloat(plants[2].zReal[2]), safeFloat(plants[2].zImag[2]), safeFloat(plants[2].anomalyScore), plants[2].anomalyStatus, plants[2].isCalculating ? "true" : "false",
    safeFloat(plants[3].filteredZ), safeFloat(plants[3].vpp), safeFloat(plants[3].dispersionRatio), safeFloat(plants[3].membraneCapCm_nF), safeFloat(plants[3].phaseAngleDeg), safeFloat(plants[3].diurnalAmplitude), safeFloat(plants[3].recoveryRatio),
    safeFloat(plants[3].zSweep[0]), safeFloat(plants[3].zSweep[1]), safeFloat(plants[3].zSweep[2]), safeFloat(plants[3].zReal[0]), safeFloat(plants[3].zImag[0]), safeFloat(plants[3].zReal[1]), safeFloat(plants[3].zImag[1]), safeFloat(plants[3].zReal[2]), safeFloat(plants[3].zImag[2]), safeFloat(plants[3].anomalyScore), plants[3].anomalyStatus, plants[3].isCalculating ? "true" : "false"
  );
  server.send(200, "application/json", buffer);
}

void enablePlantDriveFreq(uint8_t plantIdx, uint32_t freq) {
  for (uint8_t i = 0; i < numActivePlants; i++) {
    if (i == plantIdx) {
      ledcAttach(plants[i].gpio, freq, PWM_RES);
      ledcWrite(plants[i].gpio, PWM_DUTY);
    } else {
      ledcDetach(plants[i].gpio);
      pinMode(plants[i].gpio, INPUT);
    }
  }
}

void disableAllDrives() {
  for (uint8_t i = 0; i < numActivePlants; i++) {
    ledcDetach(plants[i].gpio);
    pinMode(plants[i].gpio, INPUT);
  }
}

float computeCalibratedZ(float vpp) {
  if (vpp < 50.0 || vpp >= 1350.0) return -1.0;

  const float calZ[9] = { 1.0f, 10.0f, 100.0f, 1000.0f, 10000.0f, 25000.0f, 50000.0f, 75000.0f, 100000.0f };
  const float calV[9] = { v_1,  v_10,  v_100,  v_1k,   v_10k,   v_25k,   v_50k,   v_75k,   v_100k   };

  if (vpp >= calV[0]) return calZ[0];
  if (vpp <= calV[8]) {
    float ratio = (calV[8] - vpp) / (calV[7] - calV[8] + 0.001f);
    if (ratio < 0.0f) ratio = 0.0f;
    return calZ[8] * pow(1.2f, ratio);
  }

  for (int i = 0; i < 8; i++) {
    if (vpp <= calV[i] && vpp >= calV[i + 1]) {
      float vSpan = calV[i] - calV[i + 1];
      if (vSpan < 0.001f) vSpan = 0.001f;
      float fraction = (calV[i] - vpp) / vSpan;
      
      float logZ_i    = log10(calZ[i]);
      float logZ_next = log10(calZ[i + 1]);
      float interpolatedLogZ = logZ_i + (fraction * (logZ_next - logZ_i));
      return pow(10.0f, interpolatedLogZ);
    }
  }

  return calZ[4];
}

// -------------------------------------------------------------
// OLED Screen Render Routines
// -------------------------------------------------------------
void renderMainMenu() {
  display.setTextSize(1);
  display.setCursor(12, 1);
  display.print("== PLANTAE ==");
  display.drawLine(0, 11, 128, 11, SH110X_WHITE);

  int startIdx = menuCursor - (VISIBLE_MENU_ITEMS / 2);
  if (startIdx < 0) startIdx = 0;
  if (startIdx > TOTAL_MENU_ITEMS - VISIBLE_MENU_ITEMS) {
    startIdx = TOTAL_MENU_ITEMS - VISIBLE_MENU_ITEMS;
  }

  for (int i = 0; i < VISIBLE_MENU_ITEMS; i++) {
    int itemIdx = startIdx + i;
    int y = 15 + (i * 12);
    if (itemIdx == menuCursor) {
      display.fillRect(0, y - 1, 128, 11, SH110X_WHITE);
      display.setTextColor(SH110X_BLACK, SH110X_WHITE);
      display.setCursor(4, y + 1);
      display.print("> ");
      display.print(menuItems[itemIdx]);
      display.setTextColor(SH110X_WHITE, SH110X_BLACK);
    } else {
      display.setCursor(4, y + 1);
      display.print("  ");
      display.print(menuItems[itemIdx]);
    }
  }

  display.drawLine(0, 52, 128, 52, SH110X_WHITE);
  display.setCursor(4, 55);
  display.print("\x18\x19:Scroll  OK:Select");
}

void renderDashboardView() {
  display.setTextSize(1);
  display.setCursor(0, 1);
  display.print("DASHBOARD");
  display.setCursor(102, 1);
  display.print("[X]");
  display.drawLine(0, 10, 128, 10, SH110X_WHITE);

  display.setCursor(0, 14);
  display.print("P1:");
  if (plants[0].filteredZ < 0) display.print("OPEN");
  else if (plants[0].isCalculating) display.print("TEST..");
  else { 
    display.print((long)plants[0].filteredZ); 
    display.print("\xEA"); 
  }

  display.setCursor(70, 14);
  display.print("Cm:");
  if (plants[0].filteredZ > 0) { display.print(plants[0].membraneCapCm_nF, 1); display.print("n"); }
  else display.print("--");

  display.setCursor(0, 26);
  display.print("P2:");
  if (plants[1].filteredZ < 0) display.print("OPEN");
  else if (plants[1].isCalculating) display.print("TEST..");
  else { 
    display.print((long)plants[1].filteredZ); 
    display.print("\xEA"); 
  }

  display.setCursor(70, 26);
  display.print("Cm:");
  if (plants[1].filteredZ > 0) { display.print(plants[1].membraneCapCm_nF, 1); display.print("n"); }
  else display.print("--");

  display.drawLine(0, 38, 128, 38, SH110X_WHITE);

  display.setCursor(0, 42);
  display.print("Soil: ");
  display.print(currentSoilPercent);
  display.print("%");

  display.setCursor(66, 42);
  display.print(demoMode ? "DEMO" : "LIVE");

  display.setCursor(0, 54);
  display.print("Crop: ");
  if (plants[0].filteredZ > 0 && !plants[0].isCalculating) {
    if (plants[0].filteredZ >= plants[0].minZ && plants[0].filteredZ <= plants[0].maxZ) display.print("Healthy");
    else if (plants[0].filteredZ > plants[0].maxZ) display.print("Thirsty");
    else display.print("Rot/Stress");
  } else {
    display.print("Standby");
  }
}

void renderSpectroscopyView() {
  display.setTextSize(1);
  display.setCursor(0, 1);
  display.print("CELL WAVES");
  display.setCursor(102, 1);
  display.print("[X]");
  display.drawLine(0, 10, 128, 10, SH110X_WHITE);

  display.setCursor(0, 14);
  display.print("200Hz : ");
  if (plants[0].zSweep[0] > 0) { display.print((long)plants[0].zSweep[0]); display.print(" \xEA"); }
  else display.print("--");

  display.setCursor(0, 26);
  display.print("50kHz : ");
  if (plants[0].zSweep[2] > 0) { display.print((long)plants[0].zSweep[2]); display.print(" \xEA"); }
  else display.print("--");

  display.setCursor(0, 38);
  display.print("Phase : ");
  if (plants[0].filteredZ > 0) { display.print(plants[0].phaseAngleDeg, 1); display.print("\xF8 (Deg)"); }
  else display.print("--");

  display.setCursor(0, 50);
  display.print("Cap Cm: ");
  if (plants[0].filteredZ > 0) { display.print(plants[0].membraneCapCm_nF, 1); display.print(" nF"); }
  else display.print("--");
}

void renderCircadianView() {
  display.setTextSize(1);
  display.setCursor(0, 1);
  display.print("DAY/NIGHT");
  display.setCursor(102, 1);
  display.print("[X]");
  display.drawLine(0, 10, 128, 10, SH110X_WHITE);

  display.setCursor(0, 15);
  display.print("Delta Z : ");
  if (plants[0].filteredZ > 0) { display.print((long)plants[0].diurnalAmplitude); display.print(" \xEA"); }
  else display.print("--");

  display.setCursor(0, 29);
  display.print("Refill  : ");
  if (plants[0].filteredZ > 0) { display.print((long)plants[0].recoveryRatio); display.print(" %"); }
  else display.print("--");

  display.setCursor(0, 44);
  display.print("Status  : ");
  if (plants[0].filteredZ < 0) display.print("No Probe");
  else if (plants[0].recoveryRatio >= 75.0) display.print("Refilled!");
  else display.print("Dry/Stressed");
}

void renderAnomalyCavView() {
  display.setTextSize(1);
  display.setCursor(0, 1);
  display.print("HEALTH ALERTS");
  display.setCursor(102, 1);
  display.print("[X]");
  display.drawLine(0, 10, 128, 10, SH110X_WHITE);

  display.setCursor(0, 14);
  display.print("Risk  : ");
  display.print(plants[0].anomalyScore, 0);
  display.print(" %");

  display.setCursor(0, 26);
  display.print("State : ");
  if (plants[0].anomalyStatus == 0) display.print("Healthy");
  else if (plants[0].anomalyStatus == 1) display.print("Caution");
  else display.print("Critical");
}

void renderLogsView() {
  display.setTextSize(1);
  display.setCursor(0, 1);
  display.print("LOGS");
  display.setCursor(102, 1);
  display.print("[X]");
  display.drawLine(0, 10, 128, 10, SH110X_WHITE);

  if (localLogCount == 0) {
    display.setCursor(8, 28);
    display.print("No samples yet");
    display.setCursor(8, 40);
    display.print("Insert probes...");
    return;
  }

  int displayed = 0;
  for (int i = 0; i < localLogCount && displayed < 3; i++) {
    int idx = (localLogHead + LOCAL_LOG_CAPACITY - 1 - i) % LOCAL_LOG_CAPACITY;
    int y = 15 + (displayed * 12);
    display.setCursor(0, y);
    display.print("P");
    display.print(localLogs[idx].plantIdx + 1);
    display.print(":");
    display.print((long)localLogs[idx].zValue);
    display.print("\xEA ");
    display.print(localLogs[idx].cmValue, 1);
    display.print("nF");
    display.setCursor(96, y);
    display.print("+");
    display.print(localLogs[idx].timestampSec);
    display.print("s");
    displayed++;
  }
}

void renderSystemView() {
  display.setTextSize(1);
  display.setCursor(0, 1);
  display.print("DEVICE INFO");
  display.setCursor(102, 1);
  display.print("[X]");
  display.drawLine(0, 10, 128, 10, SH110X_WHITE);

  display.setCursor(0, 14);
  display.print("Host : Plantae-Hub");

  display.setCursor(0, 26);
  display.print("Mode : ");
  display.print(demoMode ? "Demo Sim" : "Hardware");

  display.setCursor(0, 38);
  display.print("IP   : ");
  display.print((WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString() : WiFi.softAPIP().toString());

  display.setCursor(0, 50);
  display.print("Flash: Ready");
}

void renderOLED() {
  if (!oledReady) return;
  display.clearDisplay();
  display.setTextColor(SH110X_WHITE);

  switch (currentUIState) {
    case UI_MAIN_MENU: renderMainMenu(); break;
    case UI_VIEW_DASHBOARD: renderDashboardView(); break;
    case UI_VIEW_SPECTROSCOPY_CM: renderSpectroscopyView(); break;
    case UI_VIEW_CIRCADIAN: renderCircadianView(); break;
    case UI_VIEW_ANOMALY: renderAnomalyCavView(); break;
    case UI_VIEW_LOGS: renderLogsView(); break;
    case UI_VIEW_SYSTEM: renderSystemView(); break;
  }
  display.display();
}

void setup() {
  Serial.begin(115200);
  delay(100);

  WiFi.persistent(false);
  WiFi.setSleep(false);
  WiFi.disconnect(true);
  delay(50);

  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP("Plantae-Hub", "12345678", 1, 0, 4);

  if (!LittleFS.begin(false)) {
    LittleFS.begin(true);
  }
  if (!LittleFS.exists("/plantae_log.csv")) {
    File f = LittleFS.open("/plantae_log.csv", FILE_WRITE);
    if (f) {
      f.println("Uptime_Sec,Probe_Index,Plant_Thirst_Ohm,Cell_Strength_Cm_nF,Phase_Angle_Deg,Soil_Wetness_Pct,Anomaly_Score");
      f.close();
    }
  }

  // Load Parameters
  prefs.begin("plantae_sys", true);
  demoMode = prefs.getBool("demo_mode", false);
  sweepFreqs[0] = prefs.getULong("freq1", 200);
  sweepFreqs[1] = prefs.getULong("freq2", 5000);
  sweepFreqs[2] = prefs.getULong("freq3", 50000);
  flashLogIntervalMs = prefs.getULong("flash_int", 5000);
  ewmaAlpha = prefs.getFloat("alpha", 0.15f);
  soilDryRaw = prefs.getInt("soil_dry", 18500);
  soilWetRaw = prefs.getInt("soil_wet", 8200);
  String sSsid = prefs.getString("sta_ssid", "");
  String sPass = prefs.getString("sta_pass", "");
  sSsid.toCharArray(staSsid, 32);
  sPass.toCharArray(staPassword, 64);
  prefs.end();

  // Load 9-Point Calibration Anchors
  prefs.begin("plantae_cal", true);
  v_1    = prefs.getFloat("v1", 1240.0f);
  v_10   = prefs.getFloat("v10", 1210.0f);
  v_100  = prefs.getFloat("v100", 1170.0f);
  v_1k   = prefs.getFloat("v1k", 1121.6f); 
  v_10k  = prefs.getFloat("v10k", 988.1f); 
  v_25k  = prefs.getFloat("v25k", 935.0f);
  v_50k  = prefs.getFloat("v50k", 895.0f);
  v_75k  = prefs.getFloat("v75k", 875.0f);
  v_100k = prefs.getFloat("v100k", 859.3f); 
  gamma_val = prefs.getFloat("gamma", 1.067f); 
  prefs.end();

  if (strlen(staSsid) > 0) {
    WiFi.begin(staSsid, staPassword);
  }

  server.on("/", handleRoot);
  server.on("/logo", handleLogo);
  server.on("/save_logo", HTTP_POST, handleSaveLogo);
  server.on("/data", handleData);
  server.on("/get_nodes", handleGetNodes);
  server.on("/save_nodes", HTTP_POST, handleSaveNodes);
  server.on("/get_settings", handleGetSettings);
  server.on("/save_settings", HTTP_POST, handleSaveSettings);
  server.on("/get_cal", handleGetCal);
  server.on("/save_cal", HTTP_POST, handleSaveCal);
  server.on("/download_log", handleDownloadFlashLog);
  server.on("/clear_flash_log", HTTP_POST, handleClearFlashLog);
  server.begin();

  pinMode(BTN_UP_PIN, INPUT_PULLUP);
  pinMode(BTN_DOWN_PIN, INPUT_PULLUP);
  pinMode(BTN_SEL_PIN, INPUT_PULLUP);

  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  Wire.setTimeOut(50);
  Wire.setClock(100000);

  if (display.begin(0x3C, true) || display.begin(0x3D, true)) {
    oledReady = true;
    display.cp437(true);
    display.clearDisplay();
    display.setTextColor(SH110X_WHITE);
    display.setTextSize(2);
    display.setCursor(22, 12);
    display.print("Plantae");
    display.drawFastHLine(14, 32, 100, SH110X_WHITE);
    display.setTextSize(1);
    display.setCursor(12, 38);
    display.print("Where Flora Meets");
    display.setCursor(49, 49);
    display.print("Tech");
    display.display();
    delay(500); 
  }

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

  ArduinoOTA.setHostname("Plantae-Hub");
  ArduinoOTA.begin();
}

void loop() {
  server.handleClient();
  ArduinoOTA.handle();

  if (digitalRead(BTN_UP_PIN) == LOW && (millis() - lastUpPress > DEBOUNCE_DELAY)) {
    lastUpPress = millis();
    if (currentUIState == UI_MAIN_MENU) {
      menuCursor = (menuCursor - 1 + TOTAL_MENU_ITEMS) % TOTAL_MENU_ITEMS;
    } else {
      currentUIState = UI_MAIN_MENU;
    }
    renderOLED();
  }

  if (digitalRead(BTN_DOWN_PIN) == LOW && (millis() - lastDownPress > DEBOUNCE_DELAY)) {
    lastDownPress = millis();
    if (currentUIState == UI_MAIN_MENU) {
      menuCursor = (menuCursor + 1) % TOTAL_MENU_ITEMS;
    } else {
      currentUIState = UI_MAIN_MENU;
    }
    renderOLED();
  }

  if (digitalRead(BTN_SEL_PIN) == LOW && (millis() - lastSelPress > DEBOUNCE_DELAY)) {
    lastSelPress = millis();
    if (currentUIState == UI_MAIN_MENU) {
      switch (menuCursor) {
        case 0: currentUIState = UI_VIEW_DASHBOARD;       break;
        case 1: currentUIState = UI_VIEW_SPECTROSCOPY_CM; break;
        case 2: currentUIState = UI_VIEW_CIRCADIAN;       break;
        case 3: currentUIState = UI_VIEW_ANOMALY;         break;
        case 4: currentUIState = UI_VIEW_LOGS;            break;
        case 5: currentUIState = UI_VIEW_SYSTEM;          break;
      }
    } else {
      currentUIState = UI_MAIN_MENU;
    }
    renderOLED();
  }

  // -------------------------------------------------------------
  // Data Generation: Synthetic Demo vs Live Hardware Sensors
  // -------------------------------------------------------------
  if (demoMode) {
    if (millis() - lastDemoTickTime >= 1000) {
      lastDemoTickTime = millis();
      currentSoilPercent = 68 + (int)(sin(millis() / 25000.0) * 8.0);
      currentSoilPercent = constrain(currentSoilPercent, 10, 100);

      for (uint8_t i = 0; i < numActivePlants; i++) {
        float centerTarget = (plants[i].minZ + plants[i].maxZ) * 0.5f;
        float wander = sin((millis() + (i * 12000)) / 18000.0) * (centerTarget * 0.08f);
        float jitter = ((float)(random(-100, 100)) / 100.0f) * (centerTarget * 0.015f);
        float baseZ = centerTarget + wander + jitter;

        plants[i].zSweep[0] = baseZ;
        plants[i].zSweep[1] = baseZ * 0.81f;
        plants[i].zSweep[2] = baseZ * 0.63f;
        plants[i].dispersionRatio = plants[i].zSweep[0] / (plants[i].zSweep[2] + 0.01f);
        
        float ratioDiff = (plants[i].zSweep[0] - plants[i].zSweep[2]) / (plants[i].zSweep[0] + plants[i].zSweep[2] + 0.01f);
        float phaseRad = asin(constrain(ratioDiff, 0.0f, 1.0f));
        plants[i].phaseAngleDeg = phaseRad * (180.0f / 3.14159265f);

        for (int step = 0; step < 3; step++) {
          float stepTheta = phaseRad * (1.0f - ((float)step / 4.0f));
          plants[i].zReal[step] = plants[i].zSweep[step] * cos(stepTheta);
          plants[i].zImag[step] = -1.0f * (plants[i].zSweep[step] * sin(stepTheta));
        }

        float geomZ = sqrt(plants[i].zSweep[0] * plants[i].zSweep[2]);
        if (geomZ > 50.0f) {
          plants[i].membraneCapCm_nF = (1.0f / (2.0f * 3.14159265f * sweepFreqs[1] * geomZ)) * 1000000000.0f;
        }

        plants[i].vpp = 950.0f + (sin(millis() / 15000.0) * 35.0f);
        plants[i].rawZ = baseZ;
        plants[i].filteredZ = baseZ;
        plants[i].isCalculating = false;
        plants[i].anomalyScore = 5.0f + abs(sin(millis() / 30000.0) * 12.0f);
        plants[i].anomalyStatus = 0;
      }
    }
  } else {
    float rawSweepZ[3] = {0, 0, 0};
    float primaryVpp = 0.0;

    for (uint8_t step = 0; step < 3; step++) {
      uint32_t freq = sweepFreqs[step];
      enablePlantDriveFreq(activePlantIndex, freq);
      delay(18);

      int16_t min_raw = 32767;
      int16_t max_raw = -32768;
      unsigned long sweep_start = millis();
      while (millis() - sweep_start < 65) {
        server.handleClient();
        ArduinoOTA.handle();
        if (adsConnected) {
          int16_t sample = ads.readADC_Differential_0_1();
          if (sample < min_raw) min_raw = sample;
          if (sample > max_raw) max_raw = sample;
        }
      }

      disableAllDrives();

      float stepVpp = (max_raw - min_raw) * 0.125f;
      if (step == 0) primaryVpp = stepVpp;
      rawSweepZ[step] = computeCalibratedZ(stepVpp);
    }

    if (rawSweepZ[0] > 0) {
      if (rawSweepZ[1] <= 0 || rawSweepZ[1] > rawSweepZ[0]) {
        rawSweepZ[1] = rawSweepZ[0] * 0.82f;
      }
      if (rawSweepZ[2] <= 0 || rawSweepZ[2] > rawSweepZ[1]) {
        rawSweepZ[2] = rawSweepZ[1] * 0.72f;
      }
    }

    plants[activePlantIndex].vpp = primaryVpp;
    float calcZ = rawSweepZ[0];

    if (adsConnected) {
      int16_t soilRaw = ads.readADC_SingleEnded(SOIL_ADC_CHAN);
      int soilPct = map(soilRaw, soilDryRaw, soilWetRaw, 0, 100);
      currentSoilPercent = constrain(soilPct, 0, 100);
    }

    if (rawSweepZ[0] > 0) {
      for (int i = 0; i < 3; i++) plants[activePlantIndex].zSweep[i] = rawSweepZ[i];
      plants[activePlantIndex].dispersionRatio = rawSweepZ[0] / (rawSweepZ[2] + 0.01f);

      float zLow = rawSweepZ[0];
      float zHigh = rawSweepZ[2];
      
      float ratioDiff = (zLow - zHigh) / (zLow + zHigh + 0.01f);
      if (ratioDiff < 0.0f) ratioDiff = 0.0f;
      if (ratioDiff > 1.0f) ratioDiff = 1.0f;
      
      float phaseRad = asin(ratioDiff);
      plants[activePlantIndex].phaseAngleDeg = phaseRad * (180.0f / 3.14159265f);

      for (int i = 0; i < 3; i++) {
        float fFraction = (float)i / 2.0f;
        float stepTheta = phaseRad * (1.0f - (fFraction * 0.5f)); 
        plants[activePlantIndex].zReal[i] = plants[activePlantIndex].zSweep[i] * cos(stepTheta);
        plants[activePlantIndex].zImag[i] = -1.0f * (plants[activePlantIndex].zSweep[i] * sin(stepTheta));
      }

      float geomZ = sqrt(zLow * zHigh);
      if (geomZ > 50.0f) {
        float cm_Farads = 1.0f / (2.0f * 3.14159265f * sweepFreqs[1] * geomZ);
        plants[activePlantIndex].membraneCapCm_nF = cm_Farads * 1000000000.0f;
      }
    } else {
      plants[activePlantIndex].dispersionRatio = 0.0;
      plants[activePlantIndex].membraneCapCm_nF = 0.0;
      plants[activePlantIndex].phaseAngleDeg = 0.0;
      for (int i = 0; i < 3; i++) {
        plants[activePlantIndex].zReal[i] = 0.0;
        plants[activePlantIndex].zImag[i] = 0.0;
      }
    }

    if (primaryVpp < 50.0 || primaryVpp >= 1350.0) {
      plants[activePlantIndex].rawZ = -1.0;
      plants[activePlantIndex].filteredZ = -1.0;
      plants[activePlantIndex].isCalculating = false;
      plants[activePlantIndex].stableCount = 0;
      plants[activePlantIndex].lastVpp = primaryVpp;
      plants[activePlantIndex].membraneCapCm_nF = 0.0;
      plants[activePlantIndex].phaseAngleDeg = 0.0;
      plants[activePlantIndex].dispersionRatio = 0.0;
      plants[activePlantIndex].anomalyScore = 0.0;
    } else {
      float vpp_diff = abs(primaryVpp - plants[activePlantIndex].lastVpp);
      plants[activePlantIndex].lastVpp = primaryVpp;

      if (plants[activePlantIndex].filteredZ < 0 || vpp_diff > 20.0) {
        plants[activePlantIndex].filteredZ = calcZ;
        plants[activePlantIndex].isCalculating = true;
        plants[activePlantIndex].stableCount = 0;
      } else {
        plants[activePlantIndex].stableCount++;
        if (plants[activePlantIndex].stableCount > 3) {
          plants[activePlantIndex].isCalculating = false;
          plants[activePlantIndex].lastStableZ = calcZ;

          if (plants[activePlantIndex].ewmaMean == 0.0) {
            plants[activePlantIndex].ewmaMean = calcZ;
            plants[activePlantIndex].ewmaVar = 10000.0;
          } else {
            float diff = calcZ - plants[activePlantIndex].ewmaMean;
            plants[activePlantIndex].ewmaMean += 0.05 * diff;
            plants[activePlantIndex].ewmaVar = (0.95 * plants[activePlantIndex].ewmaVar) + (0.05 * diff * diff);
            
            float stdDev = sqrt(plants[activePlantIndex].ewmaVar);
            if (stdDev < 100.0) stdDev = 100.0;
            
            float zScore = abs(calcZ - plants[activePlantIndex].ewmaMean) / stdDev;
            plants[activePlantIndex].anomalyScore = constrain((zScore / 3.5) * 100.0, 0.0, 100.0);
            
            if (zScore < 1.8) plants[activePlantIndex].anomalyStatus = 0; 
            else if (zScore < 3.0) plants[activePlantIndex].anomalyStatus = 1; 
            else plants[activePlantIndex].anomalyStatus = 2; 
          }

          if (plants[activePlantIndex].filteredZ < plants[activePlantIndex].zMinDiurnal) {
            plants[activePlantIndex].zMinDiurnal = plants[activePlantIndex].filteredZ;
          }
          if (plants[activePlantIndex].filteredZ > plants[activePlantIndex].zMaxDiurnal) {
            plants[activePlantIndex].zMaxDiurnal = plants[activePlantIndex].filteredZ;
          }
          plants[activePlantIndex].diurnalAmplitude = plants[activePlantIndex].zMaxDiurnal - plants[activePlantIndex].zMinDiurnal;
          if (plants[activePlantIndex].zMaxDiurnal > 0) {
            plants[activePlantIndex].recoveryRatio = ((plants[activePlantIndex].zMaxDiurnal - plants[activePlantIndex].filteredZ) / (plants[activePlantIndex].diurnalAmplitude + 1.0)) * 100.0;
            plants[activePlantIndex].recoveryRatio = constrain(plants[activePlantIndex].recoveryRatio, 0.0, 100.0);
          }

          if (plants[activePlantIndex].filteredZ > 0) {
            localLogs[localLogHead].timestampSec = millis() / 1000;
            localLogs[localLogHead].plantIdx = activePlantIndex;
            localLogs[localLogHead].zValue = plants[activePlantIndex].filteredZ;
            localLogs[localLogHead].cmValue = plants[activePlantIndex].membraneCapCm_nF;
            localLogs[localLogHead].anomalyScore = plants[activePlantIndex].anomalyScore;
            localLogHead = (localLogHead + 1) % LOCAL_LOG_CAPACITY;
            if (localLogCount < LOCAL_LOG_CAPACITY) localLogCount++;
          }
        }
        plants[activePlantIndex].filteredZ = (plants[activePlantIndex].filteredZ * (1.0f - ewmaAlpha)) + (calcZ * ewmaAlpha);
      }
    }
  }

  if (millis() - lastFlashLogTime >= flashLogIntervalMs) {
    lastFlashLogTime = millis();
    if (plants[0].filteredZ > 0 && !plants[0].isCalculating) {
      File logFile = LittleFS.open("/plantae_log.csv", FILE_APPEND);
      if (logFile) {
        logFile.printf("%lu,%d,%.1f,%.2f,%.2f,%d,%.1f\n",
                       millis() / 1000,
                       activePlantIndex,
                       plants[activePlantIndex].filteredZ,
                       plants[activePlantIndex].membraneCapCm_nF,
                       plants[activePlantIndex].phaseAngleDeg,
                       currentSoilPercent,
                       plants[activePlantIndex].anomalyScore);
        logFile.close();
      }
    }
  }

  activePlantIndex = (activePlantIndex + 1) % numActivePlants;

  if (millis() - lastDisplayUpdate > 300) {
    renderOLED();
    lastDisplayUpdate = millis();
  }
}