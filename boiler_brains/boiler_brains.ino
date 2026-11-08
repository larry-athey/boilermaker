//------------------------------------------------------------------------------------------------
// Boilermaker SCR/SSR Brain | (CopyLeft) 2024-Present | Larry Athey (https://panhandleponics.com)
//
// You must be using a v2.x ESP32 library to compile this code. It appears that v3.x libraries do
// not contain compatible headers for certain legacy libraries that I rely on. You should also use
// the following URL in your preferences under Additional Boards Manager URLs.
//
// https://raw.githubusercontent.com/espressif/arduino-esp32/gh-pages/package_esp32_index.json
//
// The project is based on the 38 pin ESP32 WROOM-32 using the v2.0.17 board library. The board
// selection I use is the "uPesy ESP32 Wroom DevKit" but you can use any other compatible board.
// This has been tested successfully with the WROOM-DA dual antenna board if you have the extra
// cash laying around and want to use the more expensive board.
//
// Derived from the boiler management routines in my Airhead upgrade for Air Stills (and clones).
// WiFi enabled with a built-in web interface that you can access from your phone's web browser to
// control the unit. Initial configuration to set up the WiFi connection is performed using a USB
// cable and serial terminal program such as PuTTY for Windows or CoolTerm for Mac OS.
//
// Each unit on the same WiFi network can either be a master or the default of stand-alone/slave.
// During the serial configuration, you just provide the IP addresses of all slave units and your
// unit instantly sees itself as the master. It will then run the slave units in sync with itself.
// This would be used in large boilers where you have multiple high wattage heating elements that
// need to run on separate circuits/phases. You may add up to 4 slave unit IP addresses.
//
// All configuration of the temperature and power management is performed using HTTP GET requests
// to the unit's web API. This is how a master unit controls slaves on the network. This can also
// be used to implement Boilermakers into other systems without the need to wire them in and add
// code for any other system's proprietary protocols. Use a script as a translator if necessary.
//
// This controller uses either a DS18B20 temperature sensor or a thermocouple which depends on a
// MAX-6675/MAX-31855 amplifier module. The DS18B20 is my normal go-to due to their low price and
// they ore perfectly fine for use in distillation projects since they have an upper temperature
// limit of 125C/257F. Set the default value of SensorType to 1 to use a thermocouple, or use the
// necessary Web API call with your web browser to change the temperature sensor type.
//
// NOTE: When using these controllers in a master/slave setup, all 4 slaves are ran in constant
//       power mode which follows the power level of the master controller. They are still able
//       to run independently in constant power or temperature managed modes, and will maintain
//       their own settings. Also, each slave can have its own 4 slaves as well that will follow
//       what this controller tells it to do. Think of it like an Amway pyramid scheme. LOL!!!
//------------------------------------------------------------------------------------------------
#include "WiFi.h"                // ESP32 high-level WiFi connectivity library
#include "esp_wifi.h"            // ESP32 low-level WiFi connectivity library
#include "HTTPClient.h"          // HTTP client library used for communicating with slave units
#include "ESP32Ping.h"           // ICMP (ping) library from https://github.com/marian-craciunescu/ESP32Ping
#include "ota_update.h"          // Over-The-Air firmware updating library
#include "Preferences.h"         // ESP32 Flash memory read/write library
#include "OneWire.h"             // OneWire Network communications library
#include "DallasTemperature.h"   // Dallas Semiconductor DS18B20 temperature sensor library
#include "max6675.h"             // Adafruit MAX-6675 amplifier library for Type-K thermocouples
#include "QuickPID.h"            // PID calculation library from https://github.com/Dlloydev/QuickPID
#include "sTune.h"               // QuickPID autotune library from https://github.com/Dlloydev/sTune
//------------------------------------------------------------------------------------------------
#define FAN_OUT 16               // Cooling fan on/off pin (to 1K resistor, to base of 2N3904 transistor) [The PCB has this on GPIO 2, so the onboard WiFi activity LED no longer works]
//#define SCR_OUT 17             // PWM output to an SCR board (comment out if using a zero-crossing SSR)
#define ONE_WIRE 13              // 1-Wire network pin for the DS18B20 temperature sensor
#define thermoMISO 19            // MAX-6675 SPI data bus
#define thermoCS 5               // "                   "
#define thermoCLK 18             // "                   "
//------------------------------------------------------------------------------------------------
#ifndef SCR_OUT
  #include "esp_timer.h"         // High resolution timer library for use with interrupt driven code
  #include "driver/gpio.h"       // ESP-IDF GPIO library
  #define SSR_OUT GPIO_NUM_17    // Same pin as used with an SCR board

  float SSR_PWM = 2.5;           // If using an SSR, how many seconds wide is the PWM duty?
  int dutyCyclePercentage = 0;   // Low frequency PWM duty cycle percentage
  hw_timer_t *timer = NULL;      // High resolution timer library
#endif
//------------------------------------------------------------------------------------------------
OneWire oneWire(ONE_WIRE);
DallasTemperature DT(&oneWire);
MAX6675 thermocouple(thermoCLK,thermoCS,thermoMISO);
Preferences preferences;
WiFiServer Server(80);
//------------------------------------------------------------------------------------------------
bool ActiveRun = false;          // True if there's an active heating run
bool UpToTemp = false;           // True if the run startup has reached operating temperature
bool PWMenabled = false;         // True if the low speed PWM is enabled
bool TimerEnabled = false;       // True if the countdown timer is enabled;
bool TimerStarted = false;       // True if the countdown timer has started;
bool FWupdate = false;           // True if the system should start up in OTA firmware update mode
bool UpdateMode = false;         // True if the Boilermaker is running in firmware update mode
long Countdown = 0;              // Seconds left on the countdown timer
long LoopCounter = 0;            // Timekeeper for the loop to eliminate the need to delay it
long StartTime = 0;              // Start time of the current heating run
long LastAdjustment = 0;         // Time of the last power adjustment
long FallBackTime = 0;           // Time that TargetTemp was reached
float TempC = 0;                 // Current temperature reading C
float TempF = 0;                 // Current temperature reading F
float CorrectionFactor = 0;      // How much to correct temp sensor C readings (positive or negative)
float TargetTemp = 80;           // Target temperature (C) if OpMode = 1 is selected
float Deviation = 1;             // How many degrees the temperature is allowed to deviate
int ChangeWait = 120;            // How many seconds to wait between power adjustments
int CountdownMinutes = 90;       // How many minutes to run the countdown timer
int RestPeriod = 60;             // Seconds to wait after fall back before temperature management
byte SensorType = 1;             // Selected temperature sensor type: 0=MAX6675, 1=DS18B20
byte SlavesPinging = 0;          // Shows how many configured slaves are actually online
byte AdjustRate = 1;             // How much power % change to make when temperature is out of range
byte FallBackPercent = 50;       // Power % to fall back to when TargetTemp has been reached
byte StartupPercent = 50;        // Power % to start at or target power in OpMode 0
byte TuningStartup = 0;          // Used as a delay timer for the PID auto tuning to make sure the UI is fully updated
byte PowerLevel = 0;             // Current power level 0-255
byte OpMode = 1;                 // Operation mode, 0 = Constant Power, 1 = Temperature Cruise, 2 = Brewing/Fermentation
byte wifiCheckCounter = 0;       // Used to check the WiFi connection once per minute
byte wifiMode = 0;               // DHCP (0) or manual configuration (1)
String wifiSSID = "none";        // WiFi network SSID
String wifiPassword;             // WiFi network password
String wifiIP;                   // WiFi network IPV4 address
String wifiMask;                 // WiFi network subnet mask
String wifiGateway;              // WiFi network default gateway address
String wifiDNS;                  // WiFi network DNS resolver address
String slaveIP1 = "";            // Slave unit 1 IPV4 address
String slaveIP2 = "";            // Slave unit 2 IPV4 address
String slaveIP3 = "";            // Slave unit 3 IPV4 address
String slaveIP4 = "";            // Slave unit 4 IPV4 address
String DeviceName;               // Network host name and device name to be displayed in the web UI
String Uptime = "00:00:00";      // Current system uptime
String Runtime = "00:00:00";     // Current heating runtime
String TimeLeft = "00:00:00";    // Countdown time remaining
String TuningData = "n/a";       // PID auto tuning result data
String Version = "1.0.3d";       // Current release version of the project
//------------------------------------------------------------------------------------------------
// v1.0.2 add-on to provide Airhead style progressive temperature control
bool ProgressEnabled = false;    // True if progressive temperature is enabled
bool ProgressStarted = false;    // True if the original target temperature has been reached
float SavedTarget = 0;           // Used to restore the TargetTemp setting at the end of a progressive temp run
float ProgressFactor = 0.0;      // How much to increase the target temperature every 15 minutes
byte ProgressHours = 4;          // How many hours to spread ProgressRange over
byte ProgressRange = 10;         // How many degrees C to increase TargetTemp over the course of ProgressHours
int pTimer = 0;                  // 15 minute (900 second) timer placeholder
//------------------------------------------------------------------------------------------------
// v1.0.2 add-on to provide PID control in OpMode 2 (Brewing/Fermentation)
float pidOutput = 0.0;           // PID Computed PWM percentage (0-100)
float Kp = 0.1;                  // PID Proportional gain (0.1 to 15.0)
float Ki = 0.029;                // PID Integral gain (0.001 to 0.5)
float Kd = 0.1;                  // PID Derivative gain (0.0 to 2.0)
float sampleTime = 10.0;         // PID Sample time (5 to 30 seconds)
QuickPID myPID(&TempC,&pidOutput,&TargetTemp,Kp,Ki,Kd,
               QuickPID::pMode::pOnMeas,
               QuickPID::dMode::dOnMeas,
               QuickPID::iAwMode::iAwCondition,
               QuickPID::Action::direct);
// v1.0.3 add-on to provide PID auto tuning
sTune tuner(&TempC,&pidOutput,
            sTune::ZN_PID,
            sTune::directIP,
            sTune::printSUMMARY);
//------------------------------------------------------------------------------------------------
#include "slave_sync.h"          // Library for configuring and synchronizing slave units
#include "serial_config.h"       // Library for configuring WiFi connection and slave unit IP addresses
#include "web_ui.h"              // Library for the web user interface and HTTP API implementation
//-----------------------------------------------------------------------------------------------
#ifndef SCR_OUT
void IRAM_ATTR onTimer() { // Custom low frequency PWM designed specifically for SSR usage
  static uint32_t cycleCounter = 0;
  cycleCounter ++;
    
  if (cycleCounter == 10) { // Reset counter every 10 interrupts
    cycleCounter = 0;
  }

  if (cycleCounter < (dutyCyclePercentage / 10.0)) { // Turn on if within duty cycle
    gpio_set_level(SSR_OUT,1);
  } else {
    gpio_set_level(SSR_OUT,0);
  }
}
#endif
//------------------------------------------------------------------------------------------------
void setup() {
  // Enable serial communications for WiFi setup and slave IP address management
  Serial.begin(9600);
  Serial.setDebugOutput(false);
  delay(1000);
  PurgeBuffer();
  if (Serial) Serial.println("");

  // Get the last user settings from flash memory
  GetMemory();
  if (wifiSSID == "none") {
    SetMemory();
  } else {
    if ((wifiSSID != "none") && (wifiPassword != "") && (! FWupdate)) ConnectWiFi();
  }

  #ifndef SCR_OUT
  // Custom interrupt driven low speed (.1 Hz to 1 Hz) PWM for driving a solid state relay
  gpio_set_direction(SSR_OUT,GPIO_MODE_OUTPUT);
  gpio_set_level(SSR_OUT,0);
  timer = timerBegin(0,80,true); // Timer at 1 MHz, count up
  timerAttachInterrupt(timer,&onTimer,true); // Attach the PWM toggle function
  timerAlarmWrite(timer,SSR_PWM * 100000,true); // Timer trigger set to 2.5 seconds by default
  #else
  // Assign the SCR controller output pin to a PWM channel
  // For heating elements, 1 KHz to 3 KHz is used, adjust as necessary
  ledcSetup(1,2000,8);
  ledcAttachPin(SCR_OUT,1);
  ledcWrite(1,0);
  #endif
 
  myPID.SetOutputLimits(0,100);
  myPID.SetSampleTimeUs(sampleTime * 1000000); // 10 second sample time (adjustable from 5 to 30 seconds)
  myPID.SetMode(myPID.Control::automatic);

  DT.begin();
  pinMode(FAN_OUT,OUTPUT); 
  digitalWrite(FAN_OUT,LOW);
  LoopCounter = millis();
  LastAdjustment = LoopCounter;

  // FWupdate is only true if the API call was made to activate the OTA firmware updater
  if (FWupdate) {
    FWupdate = false;
    SetMemory();
    Server.end();
    UpdateMode = true;

    Serial.println("Starting Airhead Firmware Updater (AP mode)...");

    // Start WiFi Access Point
    WiFi.mode(WIFI_AP);
    uint8_t protocol = WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N;
    esp_wifi_set_protocol(WIFI_IF_AP,protocol);
    esp_wifi_set_bandwidth(WIFI_IF_AP,WIFI_BW_HT20);
    esp_wifi_set_max_tx_power(84);
    WiFi.softAP(ap_ssid,ap_password,6);
    IPAddress myIP = WiFi.softAPIP();
    Serial.print("AP IP address: ");
    Serial.println(myIP);

    // Start Bonjour/ZeroConf
    if (MDNS.begin("esp32")) {
      Serial.println("mDNS started - http://esp32.local");
    }

    // Set the server home page, sent upon browser connection
    server.on("/",HTTP_GET,[]() {
      server.send(200,"text/html",serverIndex);
    });

    // Set the OTA firmware update handler
    server.on("/update",HTTP_POST,[]() {
      server.sendHeader("Connection","close");
      server.send(200,"text/plain",(Update.hasError()) ? "FAIL" : "OK");
      ESP.restart();
    },[]() {
      HTTPUpload& upload = server.upload();
      if (upload.status == UPLOAD_FILE_START) {
        Serial.printf("Update: %s\n",upload.filename.c_str());
        if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
          Update.printError(Serial);
        }
      } else if (upload.status == UPLOAD_FILE_WRITE) {
        if (Update.write(upload.buf,upload.currentSize) != upload.currentSize) {
          Update.printError(Serial);
        }
      } else if (upload.status == UPLOAD_FILE_END) {
        if (Update.end(true)) {
          Serial.printf("Update Success: %u bytes\n",upload.totalSize);
        } else {
          Update.printError(Serial);
        }
      }
    });

    server.begin();
    Serial.println("HTTP server ready. Connect to the AP and go to 192.168.4.1");

  } else {
    if (Serial) {
      ShowConfig();
      ConfigMenu();
    }
  }
}
//------------------------------------------------------------------------------------------------
void ConnectWiFi() { // Connect to WiFi network, must be WPA2-PSK, not WPA3
  byte x = 0;
  if (Server) Server.end();
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(true);

  uint8_t protocol = WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N;
  esp_wifi_set_protocol(WIFI_IF_STA,protocol);
  esp_wifi_set_bandwidth(WIFI_IF_STA,WIFI_BW_HT20);
  esp_wifi_set_max_tx_power(84);
  if (wifiMode == 1) {
    bool Passed = true;
    int segCount = 0;
    int ipSegments[4];
    int maskSegments[4];
    int gwSegments[4];
    int dnsSegments[4];
    segCount = sscanf(wifiIP.c_str(),"%d.%d.%d.%d",&ipSegments[0],&ipSegments[1],&ipSegments[2],&ipSegments[3]);
    if (segCount != 4) {
      if (Serial) Serial.println("\nCannot parse static IP address!");
      Passed = false;
    }
    segCount = sscanf(wifiMask.c_str(),"%d.%d.%d.%d",&maskSegments[0],&maskSegments[1],&maskSegments[2],&maskSegments[3]);
    if (segCount != 4) {
      if (Serial) Serial.println("\nCannot parse subnet mask!");
      Passed = false;
    }
    segCount = sscanf(wifiGateway.c_str(),"%d.%d.%d.%d",&gwSegments[0],&gwSegments[1],&gwSegments[2],&gwSegments[3]);
    if (segCount != 4) {
      if (Serial) Serial.println("\nCannot parse gateway address!");
      Passed = false;
    }
    segCount = sscanf(wifiDNS.c_str(),"%d.%d.%d.%d",&dnsSegments[0],&dnsSegments[1],&dnsSegments[2],&dnsSegments[3]);
    if (segCount != 4) {
      if (Serial) Serial.println("\nCannot parse DNS resolver address!");
      Passed = false;
    }
    if (Passed) {
      IPAddress staticIP(ipSegments[0],ipSegments[1],ipSegments[2],ipSegments[3]);
      IPAddress subnet(maskSegments[0],maskSegments[1],maskSegments[2],maskSegments[3]);
      IPAddress gateway(gwSegments[0],gwSegments[1],gwSegments[2],gwSegments[3]);
      IPAddress dns(dnsSegments[0],dnsSegments[1],dnsSegments[2],dnsSegments[3]);
      if (! WiFi.config(staticIP,gateway,subnet,dns,dns)) {
        if (Serial) Serial.println("\nWiFi static IP configuration failed!");
        delay(2000);
      }
    } else {
      delay(2000);
    }
  }
  WiFi.setHostname(DeviceName.c_str());
  WiFi.begin(wifiSSID,wifiPassword);
  if (Serial) Serial.print("\nConnecting to WiFi ..");
  while (WiFi.status() != WL_CONNECTED) {
    if (Serial) Serial.print('.');
    delay(1000);
    x ++;
    if (x == 15) break;
  }
  if (WiFi.status() == WL_CONNECTED) {
    Server.begin();
    wifiIP = WiFi.localIP().toString();
    wifiMask = WiFi.subnetMask().toString();
    wifiGateway = WiFi.gatewayIP().toString();
    wifiDNS = WiFi.dnsIP(0).toString();
    SlavesPinging = PingAllSlaves();
  } else {
    wifiIP = "";
    wifiMask = "";
    wifiGateway = "";
    wifiDNS = "";
    if (Serial) Serial.println("\nConnection Failed!");
    delay(2000);
  }
}
//------------------------------------------------------------------------------------------------
void GetMemory() { // Get the configuration settings from flash memory on startup
  preferences.begin("prefs",true);
  wifiMode         = preferences.getUInt("wifi_mode",0);
  wifiSSID         = preferences.getString("wifi_ssid","none");
  wifiPassword     = preferences.getString("wifi_password","");
  wifiIP           = preferences.getString("wifi_ip","");
  wifiMask         = preferences.getString("wifi_mask","");
  wifiGateway      = preferences.getString("wifi_gateway","");
  wifiDNS          = preferences.getString("wifi_dns","");
  DeviceName       = preferences.getString("device_name","Boilermaker-" + WiFi.macAddress());
  slaveIP1         = preferences.getString("slave1","");
  slaveIP2         = preferences.getString("slave2","");
  slaveIP3         = preferences.getString("slave3","");
  slaveIP4         = preferences.getString("slave4","");
  CorrectionFactor = preferences.getFloat("correction",0.0);
  OpMode           = preferences.getUInt("op_mode",1);
  TargetTemp       = preferences.getFloat("target_temp",80.0);
  StartupPercent   = preferences.getUInt("startup_percent",50);
  FallBackPercent  = preferences.getUInt("fb_percent",50);
  AdjustRate       = preferences.getUInt("adjust_rate",1);
  Deviation        = preferences.getFloat("deviation",1.0);
  ChangeWait       = preferences.getUInt("change_wait",120);
  RestPeriod       = preferences.getUInt("rest_period",60);
  SensorType       = preferences.getUInt("sensor_type",1);
  ProgressEnabled  = preferences.getBool("prog_enabled",false);
  ProgressHours    = preferences.getUInt("progress_hours",4);
  ProgressRange    = preferences.getUInt("progress_range",10);
  Kp               = preferences.getFloat("pid_kp",1.0);
  Ki               = preferences.getFloat("pid_ki",0.005);
  Kd               = preferences.getFloat("pid_kd",1.0);
  sampleTime       = preferences.getFloat("pid_sampletime",10.0);
  TimerEnabled     = preferences.getBool("timer_enabled",false);
  CountdownMinutes = preferences.getUInt("timer_minutes",90);
  FWupdate         = preferences.getBool("fw_update",false);
  #ifndef SCR_OUT
  SSR_PWM          = preferences.getFloat("ssr_pwm",2.5);
  #endif
  preferences.end();
}
//------------------------------------------------------------------------------------------------
void SetMemory() { // Update flash memory with the current configuration settings
  preferences.begin("prefs",false);
  preferences.putUInt("wifi_mode",wifiMode);
  preferences.putString("wifi_ssid",wifiSSID);
  preferences.putString("wifi_password",wifiPassword);
  preferences.putString("wifi_ip",wifiIP);
  preferences.putString("wifi_mask",wifiMask);
  preferences.putString("wifi_gateway",wifiGateway);
  preferences.putString("wifi_dns",wifiDNS);
  preferences.putString("device_name",DeviceName);
  preferences.putString("slave1",slaveIP1);
  preferences.putString("slave2",slaveIP2);
  preferences.putString("slave3",slaveIP3);
  preferences.putString("slave4",slaveIP4);
  preferences.putFloat("correction",CorrectionFactor);
  preferences.putUInt("op_mode",OpMode);
  preferences.putFloat("target_temp",TargetTemp);
  preferences.putUInt("startup_percent",StartupPercent);
  preferences.putUInt("fb_percent",FallBackPercent);
  preferences.putUInt("adjust_rate",AdjustRate);
  preferences.putFloat("deviation",Deviation);
  preferences.putUInt("change_wait",ChangeWait);
  preferences.putUInt("rest_period",RestPeriod);
  preferences.putUInt("sensor_type",SensorType);
  preferences.putBool("prog_enabled",ProgressEnabled);
  preferences.putUInt("progress_hours",ProgressHours);
  preferences.putUInt("progress_range",ProgressRange);
  preferences.putFloat("pid_kp",Kp);
  preferences.putFloat("pid_ki",Ki);
  preferences.putFloat("pid_kd",Kd);
  preferences.putFloat("pid_sampletime",sampleTime);
  preferences.putBool("timer_enabled",TimerEnabled);
  preferences.putUInt("timer_minutes",CountdownMinutes);
  preferences.putBool("fw_update",FWupdate);
  #ifndef SCR_OUT
  preferences.putFloat("ssr_pwm",SSR_PWM);
  #endif
  preferences.end();
}
//------------------------------------------------------------------------------------------------
void TempUpdate() { // Update the temperature sensor values
  if (SensorType == 1) {
    DT.requestTemperatures();
    float Test = DT.getTempCByIndex(0); // Returns -127.00 if the device reading fails
    if (Test > -127.00) TempC = Test;
  } else {
    TempC = thermocouple.readCelsius();
  }
  TempC += CorrectionFactor; // CorrectionFactor can be a positive or negative value to calibrate
  TempF = TempC * 9 / 5 + 32;
}
//-----------------------------------------------------------------------------------------------
void PowerAdjust(byte Percent) { // Set the SCR board or SSR timing to a target power percentage
  LastAdjustment = millis();
  #ifndef SCR_OUT
  // This is a digital power controller, there are only on and off states
  dutyCyclePercentage = Percent;
  PowerLevel = round(Percent * 2.55);
  #else
  // This is an analog power controller, first set the power level to zero
  // and rest 1 second so all of the capacitors can fully discharge
  ledcWrite(1,0);
  delay(1000);
  // Then progressively adjust the power level up to the requested percentage
  if (Percent > 0) {
    PowerLevel = round(Percent * 2.55);
    float x = 2.55;
    while (x <= PowerLevel) {
      ledcWrite(1,x); // Function appears to round x on its own, no errors thrown
      delay(10);
      x += 2.55;
    }
  } else {
    PowerLevel = 0;
  }
  #endif
  UpdateAllSlaves("/?power=" + String(Percent));
}
//-----------------------------------------------------------------------------------------------
void RunState(byte State) { // Toggle the active heating run state
  if (State == 1) {
    #ifndef SCR_OUT
    timerAlarmEnable(timer);
    PWMenabled = true;
    #endif
    StartTime = millis();
    ActiveRun = true;
    UpToTemp  = false;
    TimerStarted = false;
    Countdown = CountdownMinutes * 60;
    SavedTarget = TargetTemp;
    ProgressStarted = false;
    ProgressFactor = float(ProgressRange) / float(ProgressHours * 4);
    TuningStartup = 0;
    pTimer = 0;
    digitalWrite(FAN_OUT,HIGH);
    UpdateAllSlaves("/?data_0=0");
    UpdateAllSlaves("/start-run");
    myPID.Reset();
    myPID.SetTunings(Kp,Ki,Kd);
    if (OpMode == 2) {
      myPID.SetMode(myPID.Control::automatic);
    } else {
      myPID.SetMode(myPID.Control::manual);
    }
    myPID.SetSampleTimeUs(sampleTime * 1000000);
    if ((OpMode != 2) && (OpMode != 4)) PowerAdjust(StartupPercent);
  } else {
    Runtime = "00:00:00";
    ActiveRun = false;
    TimerStarted = false;
    digitalWrite(FAN_OUT,LOW);
    PowerAdjust(0);
    UpdateAllSlaves("/stop-run");
    TargetTemp = SavedTarget;
    SetMemory();
    #ifndef SCR_OUT
    timerAlarmDisable(timer);
    gpio_set_level(SSR_OUT,0);
    PWMenabled = false;
    #endif
  }
}
//-----------------------------------------------------------------------------------------------
String HandleAPI(String Header) { // Handle HTTP API calls (this ain't gonna be pretty)
  //if (Serial) Serial.println("\n" + Header);
  Header.remove(0,4); // Delete the "GET " from the beginning
  Header.remove(Header.indexOf(" HTTP/1.1"),9); // Delete the " HTTP/1.1" from the end
  if (Header == "/ajax-livedata") { // Web UI update, live data card
    return LiveData();
  } else if (Header == "/ajax-settings") { // Web UI update, settings card
    return SettingsData();
  } else if (Header == "/ajax-timer") { // Web UI update, countdown timer card
    return TimerData();
  } else if (Header == "/ajax-progress") { // Web UI update, progressive temperature card
    return ProgressData();
  } else if (Header.indexOf("/?data_0=") == 0) { // Set Operation Mode
    if (ActiveRun) {
      return jsonFailure;
    } else {
      Header.remove(0,9);
      OpMode = Header.toInt();
      if (OpMode < 0) OpMode = 0;
      if (OpMode > 4) OpMode = 4;
      SetMemory();
      return jsonSuccess;
    }
  } else if (Header.indexOf("/?data_1=") == 0) { // Set Target Temperature
    Header.remove(0,9);
    TargetTemp = Header.toFloat();
    if (TargetTemp < 0) TargetTemp = 0;
    if (TargetTemp > 260) TargetTemp = 260;
    SetMemory();
    return jsonSuccess;
  } else if (Header.indexOf("/?data_2=") == 0) { // Set Startup Power
    Header.remove(0,9);
    StartupPercent = Header.toInt();
    if (StartupPercent < 1) StartupPercent = 1;
    if (StartupPercent > 100) StartupPercent = 100;
    SetMemory();
    if ((OpMode == 0) && (ActiveRun)) PowerAdjust(StartupPercent);
    return jsonSuccess;
  } else if (Header.indexOf("/?data_3=") == 0) { // Set Fallback Power
    Header.remove(0,9);
    FallBackPercent = Header.toInt();
    if (FallBackPercent < 1) FallBackPercent = 1;
    if (FallBackPercent > 100) FallBackPercent = 100;
    SetMemory();
    return jsonSuccess;
  } else if (Header.indexOf("/?data_4=") == 0) { // Set Adjustment Rate
    Header.remove(0,9);
    AdjustRate = Header.toInt();
    if (AdjustRate < 1) AdjustRate = 1;
    if (AdjustRate > 100) AdjustRate = 100;
    SetMemory();
    return jsonSuccess;
  } else if (Header.indexOf("/?data_5=") == 0) { // Set Deviation Rate
    Header.remove(0,9);
    Deviation = Header.toFloat();
    if (Deviation < 0.1) Deviation = 0.1;
    if (Deviation > 5) Deviation = 5;
    SetMemory();
    return jsonSuccess;
  } else if (Header.indexOf("/?data_6=") == 0) { // Set Change Wait Time
    Header.remove(0,9);
    ChangeWait = Header.toInt();
    if (ChangeWait < 1) ChangeWait = 1;
    if (ChangeWait > 1000) ChangeWait = 1000;
    SetMemory();
    return jsonSuccess;
  } else if (Header.indexOf("/?data_7=") == 0) { // Set Rest Period
    Header.remove(0,9);
    RestPeriod = Header.toInt();
    if (RestPeriod < 1) RestPeriod = 1;
    if (RestPeriod > 1000) RestPeriod = 1000;
    SetMemory();
    return jsonSuccess;
  } else if (Header.indexOf("/?data_8=") == 0) { // PID Kp gain
    Header.remove(0,9);
    Kp = Header.toFloat();
    if (Kp < 0.1) Kp = 0.1;
    if (Kp > 15) Kp = 15;
    SetMemory();
    if (! ActiveRun) myPID.SetTunings(Kp,Ki,Kd);
    return jsonSuccess;
  } else if (Header.indexOf("/?data_9=") == 0) { // PID Ki gain
    Header.remove(0,9);
    Ki = Header.toFloat();
    if (Ki < 0.001) Ki = 0.001;
    if (Ki > 0.5) Ki = 0.5;
    SetMemory();
    if (! ActiveRun) myPID.SetTunings(Kp,Ki,Kd);
    return jsonSuccess;
  } else if (Header.indexOf("/?data_10=") == 0) { // PID Kd gain
    Header.remove(0,10);
    Kd = Header.toFloat();
    if (Kd < 0.001) Kd = 0.001;
    if (Kd > 2.0) Kd = 2.0;
    SetMemory();
    if (! ActiveRun) myPID.SetTunings(Kp,Ki,Kd);
    return jsonSuccess;
  } else if (Header.indexOf("/?data_11=") == 0) { // PID sample time
    Header.remove(0,10);
    sampleTime = Header.toFloat();
    if (sampleTime < 0.001) sampleTime = 0.001;
    if (sampleTime > 0.5) sampleTime = 0.5;
    SetMemory();
    if (! ActiveRun) myPID.SetSampleTimeUs(sampleTime * 1000000);
    return jsonSuccess;
  #ifndef SCR_OUT
  } else if (Header.indexOf("/?data_12=") == 0) { // Set new SSR_PWM value
    Header.remove(0,10);
    SSR_PWM = Header.toFloat();
    if (SSR_PWM < 1) SSR_PWM = 1.0;
    if (SSR_PWM > 5) SSR_PWM = 5.0;
    SetMemory();
    if (! PWMenabled) timerAlarmWrite(timer,SSR_PWM * 100000,true);
    return jsonSuccess;
  #endif
  } else if (Header.indexOf("/?data_13=") == 0) { // Progressive temperature on/off
    if (ActiveRun) {
      return jsonFailure;
    } else {
      Header.remove(0,10);
      if (Header.toInt() == 1) {
        ProgressEnabled = true;
      } else {
        ProgressEnabled = false;
      }
      SetMemory();
      return jsonSuccess;
    }
  } else if (Header.indexOf("/?data_14=") == 0) { // Progressive temperature range
    if (ActiveRun) {
      return jsonFailure;
    } else {
      Header.remove(0,10);
      ProgressRange = Header.toInt();
      if (ProgressRange < 1) ProgressRange = 1;
      if (ProgressRange > 50) ProgressRange = 50;
      SetMemory();
      return jsonSuccess;
    }
  } else if (Header.indexOf("/?data_15=") == 0) { // Progressive temperature time
    if (ActiveRun) {
      return jsonFailure;
    } else {
      Header.remove(0,10);
      ProgressHours = Header.toInt();
      if (ProgressHours < 1) ProgressHours = 1;
      if (ProgressHours > 50) ProgressHours = 24;
      SetMemory();
      return jsonSuccess;
    }
  } else if (Header.indexOf("/?data_16=") == 0) { // Countdown timer on/off
    if (ActiveRun) {
      return jsonFailure;
    } else {
      Header.remove(0,10);
      if (Header.toInt() == 1) {
        TimerEnabled = true;
      } else {
        TimerEnabled = false;
      }
      SetMemory();
      return jsonSuccess;
    }
  } else if (Header.indexOf("/?data_17=") == 0) { // Countdown timer minutes
    if (ActiveRun) {
      return jsonFailure;
    } else {
      Header.remove(0,10);
      CountdownMinutes = Header.toInt();
      if (CountdownMinutes < 1) CountdownMinutes = 1;
      if (CountdownMinutes > 1440) CountdownMinutes = 1440;
      SetMemory();
      return jsonSuccess;
    }
  } else if (Header == "/form-0") { // Get Form: Operation Mode
    return get_Form(0);
  } else if (Header == "/form-1") { // Get Form: Target Temperature
    return get_Form(1);
  } else if (Header == "/form-2") { // Get Form: Startup Power
    return get_Form(2);
  } else if (Header == "/form-3") { // Get Form: Fallback Power
    return get_Form(3);
  } else if (Header == "/form-4") { // Get Form: Adjustment Rate
    return get_Form(4);
  } else if (Header == "/form-5") { // Get Form: Deviation Rate
    return get_Form(5);
  } else if (Header == "/form-6") { // Get Form: Change Wait Time
    return get_Form(6);
  } else if (Header == "/form-7") { // Get Form: Rest Period
    return get_Form(7);
  } else if (Header == "/form-8") { // Get Form: PID Kp gain
    return get_Form(8);
  } else if (Header == "/form-9") { // Get Form: PID Ki gain
    return get_Form(9);
  } else if (Header == "/form-10") { // Get Form: PID Kd gain
    return get_Form(10);
  } else if (Header == "/form-11") { // Get Form: PID sample time
    return get_Form(11);
  } else if (Header == "/form-12") { // Get Form: SSR_PWM time
    return get_Form(12);
  } else if (Header == "/form-13") { // Get Form: Progressive temp on/off
    return get_Form(13);
  } else if (Header == "/form-14") { // Get Form: Progressive temp range
    return get_Form(14);
  } else if (Header == "/form-15") { // Get Form: Progressive temp time
    return get_Form(15);
  } else if (Header == "/form-16") { // Get Form: Countdown timer on/off
    return get_Form(16);
  } else if (Header == "/form-17") { // Get Form: Countdown timer minutes
    return get_Form(17);
  } else if (Header == "/get-correctionfactor") { // Get the CorrectionFactor value
    return String(CorrectionFactor);
  } else if (Header == "/get-opmode") { // Get current operation mode
    return String(OpMode);
  } else if (Header == "/get-power") { // Get current power percentage
    return String(round(0.392156863 * PowerLevel),0);
  } else if (Header == "/get-slaveip1") { // Get slave 1 IP address
    if (slaveIP1 != "") {
      return slaveIP1;
    } else {
      return "0.0.0.0";
    }
  } else if (Header == "/get-slaveip2") { // Get slave 2 IP address
    if (slaveIP2 != "") {
      return slaveIP2;
    } else {
      return "0.0.0.0";
    }
  } else if (Header == "/get-slaveip3") { // Get slave 3 IP address
    if (slaveIP3 != "") {
      return slaveIP3;
    } else {
      return "0.0.0.0";
    }
  } else if (Header == "/get-slaveip4") { // Get slave 4 IP address
    if (slaveIP4 != "") {
      return slaveIP4;
    } else {
      return "0.0.0.0";
    }
  #ifndef SCR_OUT
  } else if (Header == "/get-ssrpwm") { // Get the SSR_PWM value
    return String(SSR_PWM);
  #endif
  } else if (Header == "/get-runtime") { // Get current heating runtime (seconds)
    if (ActiveRun) {
      return String((millis() - StartTime) / 1000);
    } else {
      return "0";
    }
  } else if (Header == "/get-sensortype") { // Get the current temerature sensor type
    return String(SensorType);
  } else if (Header == "/get-tempc") { // Get current Temp C reading
    return String(TempC,1);
  } else if (Header == "/get-tempf") { // Get current Temp F reading
    return String(TempF,1);
  } else if (Header == "/get-uptime") { // Get current system uptime (seconds)
    return String(millis() / 1000);
  } else if (Header == "/get-wifistats") { // Get current WiFi channel and signal level
    return "WiFi Channel: " + String(WiFi.channel()) + "\n" + "WiFi Signal: " + String(WiFi.RSSI());
  } else if (Header == "/update-firmware") { // Set firmware update mode flag and reboot
    if (! ActiveRun) {
      FWupdate = true;
      SetMemory();
      return "Restarting in OTA firmware update mode...";
    } else {
      return "Cannot enable firmware updater during an active run.";
    }
  } else if (Header.indexOf("/?power=") == 0) { // Slave mode power jump
    if ((ActiveRun) && (OpMode == 0)) {
      Header.remove(0,8);
      if (Header.toInt() < 1) Header = "1";
      if (Header.toInt() > 100) Header = "100";
      PowerAdjust(Header.toInt());
      return jsonSuccess;
    } else {
      return jsonFailure;
    }
  } else if (Header == "/reboot") { // Reboot the controller
    return "Rebooting...";
  } else if (Header.indexOf("/?set-correctionfactor=") == 0) { // Set new CorrectionFactor value
    Header.remove(0,23);
    CorrectionFactor = Header.toFloat();
    if (CorrectionFactor < -15) CorrectionFactor = -15.0;
    if (CorrectionFactor > 15) CorrectionFactor = 15.0;
    SetMemory();
    return jsonSuccess;
  } else if (Header.indexOf("/?set-sensortype=") == 0) { // Set temperature sensor type
    Header.remove(0,17);
    if (Header.toInt() < 0) Header = "0";
    if (Header.toInt() > 1) Header = "1";
    SensorType = Header.toInt();
    SetMemory();
    return jsonSuccess;
  } else if (Header.indexOf("/?set-slaveip1=") == 0) { // Set new slaveIP1 address
    Header.remove(0,15);
    if (isValidIP(Header)) {
      if (Header == "0.0.0.0") Header = "";
      slaveIP1 = Header;
      SetMemory();
      return jsonSuccess;
    } else {
      return jsonFailure;
    }
  } else if (Header.indexOf("/?set-slaveip2=") == 0) { // Set new slaveIP2 address
    Header.remove(0,15);
    if (isValidIP(Header)) {
      if (Header == "0.0.0.0") Header = "";
      slaveIP2 = Header;
      SetMemory();
      return jsonSuccess;
    } else {
      return jsonFailure;
    }
  } else if (Header.indexOf("/?set-slaveip3=") == 0) { // Set new slaveIP3 address
    Header.remove(0,15);
    if (isValidIP(Header)) {
      if (Header == "0.0.0.0") Header = "";
      slaveIP3 = Header;
      SetMemory();
      return jsonSuccess;
    } else {
      return jsonFailure;
    }
  } else if (Header.indexOf("/?set-slaveip4=") == 0) { // Set new slaveIP4 address
    Header.remove(0,15);
    if (isValidIP(Header)) {
      if (Header == "0.0.0.0") Header = "";
      slaveIP4 = Header;
      SetMemory();
      return jsonSuccess;
    } else {
      return jsonFailure;
    }
  } else if (Header == "/start-run") { // Start a heating run
    if (! ActiveRun) RunState(1);
    return jsonSuccess;
  } else if (Header == "/stop-run") { // Stop the heating run
    RunState(0);
    return jsonSuccess;
  } else if (Header == "/toggle-run") { // Toggle the current run status
    if (ActiveRun) {
      RunState(0);
    } else {
      RunState(1);
    }
    return jsonSuccess;
  } else {
    return HomePage(); // Always send the home page if no recognized queries are received
  }
}
//-----------------------------------------------------------------------------------------------
void HandleSerialInput() { // Handle user configuration via the serial console
  String Option = ReadInput();
  PurgeBuffer();
  Serial.println("\n");
  if (Option == "0" ) {
    get_DeviceName();
  } else if (Option == "1" ) {
    get_wifiSSID();
    if (wifiSSID == "") wifiSSID == "none";
  } else if (Option == "2" ) {
    get_wifiPassword();
  } else if (Option == "3" ) {
    get_wifiMode();
  } else if (Option == "4" ) {
    WiFi.disconnect();
    delay(500);
    if ((wifiSSID != "none") && (wifiPassword != "")) ConnectWiFi();
  } else if (Option == "5" ) {
    get_SlaveIP1();
    if ((slaveIP1 == "0.0.0.0") || (! isValidIP(slaveIP1))) slaveIP1 = "";
  } else if (Option == "6" ) {
    get_SlaveIP2();
    if ((slaveIP2 == "0.0.0.0") || (! isValidIP(slaveIP2))) slaveIP2 = "";
  } else if (Option == "7" ) {
    get_SlaveIP3();
    if ((slaveIP3 == "0.0.0.0") || (! isValidIP(slaveIP3))) slaveIP3 = "";
  } else if (Option == "8" ) {
    get_SlaveIP4();
    if ((slaveIP4 == "0.0.0.0") || (! isValidIP(slaveIP4))) slaveIP4 = "";
  } else if (Option == "9" ) {
    get_CorrectionFactor();
    if (CorrectionFactor < -15) CorrectionFactor = -15.0;
    if (CorrectionFactor > 15) CorrectionFactor = 15.0;
  }
  SetMemory();
  ShowConfig();
  ConfigMenu();
}
//------------------------------------------------------------------------------------------------
void performAutotune(byte Mode) { // Autotune the PID controller
  float Kpp = 0.0f,Kii = 0.0f,Kdd = 0.0f;
  char rTime[10];
  myPID.SetMode(myPID.Control::manual);
  pidOutput = 0.0f;
  
  if (Serial) {
    Serial.printf("\n=== Autotune starting for mode %d ===\n",Mode);
    Serial.println("Ensure the boiler is not empty");
  }

  // Preheat the boiler
  if (Serial) Serial.println("Preheating boiler to 66C/150F at 90% power...");
  PowerAdjust(90);
  while (TempC < 66) { 
    TempUpdate();
    if (Serial) Serial.printf("Boiler temperature (C): %.2f\n",TempC);
    delay(1000);
  }

  // Fall back to 0% power and rest 15 seconds before autotuning
  PowerAdjust(0);
  delay(15000);

  if (Mode == 1) {
    tuner.SetTuningMethod(sTune::NoOvershoot_PID); // Mash
    tuner.Configure(30.0f, 100.0f, 0.0f, 45.0f, 1200, 30, 300);
  } else {
    tuner.SetTuningMethod(sTune::ZN_PID); // Wash or Water
    tuner.Configure(40.0f, 100.0f, 0.0f, 55.0f, 1200, 30, 300);
  }

  tuner.SetEmergencyStop(110.0f);

  DT.setResolution(10);
  LoopCounter = millis();
  StartTime = LoopCounter;

  while (true) {
    unsigned long CurrentTime = millis();
    TempUpdate();

    uint8_t status = tuner.Run();

    static float lastOut = -1;
    if (round(pidOutput) != lastOut) { // Safety net in case slaves are in use, only call PowerAdjust() when a change in power is actually needed, not every 200ms
      lastOut = round(pidOutput);
      PowerAdjust(lastOut);
    }

    if (CurrentTime - LoopCounter >= 1000) {
      unsigned long allSeconds = (CurrentTime - StartTime) / 1000;
      int runHours = allSeconds / 3600;
      int secsRemaining = allSeconds % 3600;
      int runMinutes = secsRemaining / 60;
      int runSeconds = secsRemaining % 60;
      if (Serial) {
        sprintf(rTime,"%02u:%02u:%02u",runHours,runMinutes,runSeconds);
        Serial.println("PID Tuning Progress " + String(rTime));
        Serial.printf("status=%u  pidOutput=%.1f  TempC=%.2f\n",status,pidOutput,TempC);
      }
      LoopCounter = CurrentTime;
    }

    if (status == tuner.tunings) { // Test finished
      tuner.GetAutoTunings(&Kpp,&Kii,&Kdd);

      if (Serial) {
        Serial.println("Autotune complete!");
        Serial.printf("New Kp = %.4f\n",Kpp);
        Serial.printf("New Ki = %.4f\n",Kii);
        Serial.printf("New Kd = %.4f\n",Kdd);
      }

      break;
    }

    delay(200);
    yield();
  }

  DT.setResolution(12);
  PowerAdjust(0);

  // Reject NaN / Inf / zero / negative tuning values
  bool valid = isfinite(Kpp) && isfinite(Kii) && isfinite(Kdd) && (Kpp > 0.0f) && (Kpp <= 15.0f) && (Kii >= 0.0f) && (Kii <= 0.5f) && (Kdd >= 0.0f) && (Kdd <= 2.0f);

  if (valid) {
    // Update myPID with the new gain values
    Kp = Kpp;
    Ki = Kii;
    Kd = Kdd;
    myPID.SetTunings(Kp,Ki,Kd);
    SetMemory();
  } else {
    // Keep the defaults (or previous good values you already have stored)
    if (Serial) Serial.println("PID auto tune failed - keeping existing settings");
  }

  char buf[192];
  snprintf(buf,sizeof(buf),
           "Ku=%.3f Dt=%.1f Tau=%.1f → Kp=%.3f Ki=%.3f Kd=%.3f (valid=%d)",
           tuner.GetProcessGain(),
           tuner.GetDeadTime(),
           tuner.GetTau(),
           Kpp,Kii,Kdd,valid);
  TuningData = buf;
  if (Serial) Serial.println(buf);

  RunState(0);
}
//-----------------------------------------------------------------------------------------------
void loop() {
  if (UpdateMode) { // Firmware update mode is running
    server.handleClient();
    delay(1);
    return;
  }

  int CurrentPercent = round(0.392156863 * PowerLevel);
  unsigned long CurrentTime = millis();
  Uptime = formatMillis(CurrentTime);
  wifiCheckCounter ++;
  if (CurrentTime > 4200000000) {
    // Reboot the system if we're reaching the maximum long integer value of CurrentTime (49 days)
    ESP.restart();
  }
  // Check for HTTP API calls and handle as necessary
  WiFiClient Client = Server.available();
  if (Client) {
    long PreviousTime = CurrentTime;
    String Header = "";
    while (Client.connected() && CurrentTime - PreviousTime <= 2000) { // 2 second connection timeout
      CurrentTime = millis();
      if (Client.available()) {
        char c = Client.read();
        if ((c != '\r') && (c != '\n')) Header += c;
        if (c == '\n') {
          if (Header.indexOf("GET ") == 0) {
            String Content = HandleAPI(Header);
            Client.println(Content);
            if ((Content == "Rebooting...") || (FWupdate)) { // Need to wait to reboot until after the response is sent
              Client.stop();
              delay(1000);
              ESP.restart();
            }
            break;
          }
        }
      }
    }
    Client.stop();
  }
  // Check for serial console input and handle as necessary
  if ((Serial) && (Serial.available())) HandleSerialInput();
  if (CurrentTime - LoopCounter >= 1000) {
    TempUpdate();
    if (OpMode ==  4) TuningStartup ++;
    // Countdown timer, commonly used in brewing, not so much in distillation
    if (TimerStarted) {
      Countdown --;
      TimeLeft = formatMillis(Countdown * 1000);
      if (Countdown == 0) RunState(0);
    }
    if (ActiveRun) {
      Runtime = formatMillis(CurrentTime - StartTime);
      if ((TimerEnabled) && ((OpMode == 0) || (TempC >= TargetTemp))) TimerStarted = true; // Timer begins after target temp is met or as soon as Constant Power mode is started
      if ((ProgressEnabled) && (OpMode > 0)) {
        if (TempC >= TargetTemp) ProgressStarted = true; // Progressive temperature begins when TargetTemp is first reached
        if (ProgressStarted) {
          pTimer ++;
          if (pTimer == 900) { // TargetTemp increases happen every 15 minutes
            pTimer = 0;
            if (TargetTemp < (SavedTarget + ProgressRange)) {
              TargetTemp += ProgressFactor;
              if (TargetTemp > 260) TargetTemp = 260;
              SetMemory();
            }
          }
        }
      }
      if ((OpMode == 1) || (OpMode == 3)) { // OpMode 1 is temperature cruise mode, OpMode 3 jumps to OpMode 2 after the power fallback
        if (! UpToTemp) {
          if (TempC >= TargetTemp) { // Target temperature has been reached
            UpToTemp = true;
            FallBackTime = millis();
            CurrentPercent = FallBackPercent;
            if (OpMode == 3) { // Transition to the PID controller
              myPID.SetOutputSum(float(CurrentPercent));
              myPID.SetMode(myPID.Control::automatic);
              OpMode = 2;
            } else { // Perform power level fallback
              PowerAdjust(CurrentPercent);
            }
          } else { // Progressively increase power until target temperature has been reached
            if (CurrentTime - LastAdjustment >= (ChangeWait * 1000)) {
              CurrentPercent += AdjustRate;
              if (CurrentPercent > 100) CurrentPercent = 100;
              PowerAdjust(CurrentPercent);
            }
          }
        } else {
          if (CurrentTime - FallBackTime >= (RestPeriod * 1000)) {
            if (CurrentTime - LastAdjustment >= (ChangeWait * 1000)) {
              if (TempC >= (TargetTemp + Deviation)) { // Over temperature
                CurrentPercent -= AdjustRate;
                if (CurrentPercent < 1) CurrentPercent = 1;
                PowerAdjust(CurrentPercent); // Decrease power
              } else if (TempC <= (TargetTemp - Deviation)) { // Under temperature
                CurrentPercent += AdjustRate;
                if (CurrentPercent > 100) CurrentPercent = 100;
                PowerAdjust(CurrentPercent); // Increase power
              }
            }
          }
        }
      } else if (OpMode == 2) { // OpMode 2 is brewing/fermentation temperature mode (PID controller)
        if (myPID.Compute()) PowerAdjust(round(pidOutput));
      } else if (OpMode == 4) { // OpMode 4 is PID auto tuning mode
        if (TuningStartup >= 15) performAutotune(0); // This is 100% blocking other than serial output, no web UI updates or API functions will work while this is running
      } else { // OpMode 0 is constant power, no temperature management

      }
    }
    if (wifiCheckCounter >= 60) {
      bool PingTest = Ping.ping(wifiGateway.c_str(),2);
      if ((WiFi.status() != WL_CONNECTED) || (! PingTest)) { // Reconnect WiFi if we got dropped
        WiFi.disconnect(true);
        delay(250);
        if ((wifiSSID != "none") && (wifiPassword != "")) {
          WiFi.mode(WIFI_OFF);
          delay(500);
          ConnectWiFi();
        }
      }
      SlavesPinging = PingAllSlaves();
      wifiCheckCounter = 0;
    }
    LoopCounter = CurrentTime;
  }
}
//------------------------------------------------------------------------------------------------
/*
// Create & run a new sketch with the following code to fully erase the flash memory of an ESP32

#include <nvs_flash.h>

void setup() {
  nvs_flash_erase(); // erase the NVS partition and...
  nvs_flash_init();  // initialize the NVS partition.
  while(true);
}

void loop() {

}
*/
//------------------------------------------------------------------------------------------------
