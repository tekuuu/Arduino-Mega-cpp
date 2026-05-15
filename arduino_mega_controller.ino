#include <HX711.h>
#include <Keypad.h>
#include <LiquidCrystal.h>
#include <Servo.h>

namespace {

LiquidCrystal lcd(8, 9, 4, 5, 6, 7);

const byte kRows = 4;
const byte kCols = 4;
char keymap[kRows][kCols] = {
    {'1', '2', '3', 'A'},
    {'4', '5', '6', 'B'},
    {'7', '8', '9', 'C'},
    {'*', '0', '#', 'D'},
};
byte rowPins[kRows] = {30, 31, 32, 33};
byte colPins[kCols] = {34, 35, 36, 37};
Keypad keypad = Keypad(makeKeymap(keymap), rowPins, colPins, kRows, kCols);

const int kHxDoutPin = 38;
const int kHxSckPin = 39;
HX711 scale;

const int kHopperServoPins[4] = {22, 23, 24, 25};
Servo hopperServos[4];

const int kTrayServoPin = 26;
Servo trayServo;

const bool kUseMixerGateServo = false;
const int kMixerGateServoPin = 27;
Servo mixerGateServo;

const int kWaterPumpPin = 40;
const int kOilPumpPin = 41;

const int kMixerIn1 = 42;
const int kMixerIn2 = 43;

const int kConveyorIn1 = 44;
const int kConveyorIn2 = 45;

const long kEspBaudRate = 9600;
const char *kDeviceId = "mega-1";

const float kScaleCalibrationFactor = 420.0f;
const float kWeightToleranceGrams = 5.0f;
const byte kStableHitCountRequired = 4;
const unsigned long kWeightSampleDelayMs = 60;
const unsigned long kWeightReportIntervalMs = 350;
const unsigned long kIngredientTimeoutMs = 20000;
const unsigned long kScaleReadyTimeoutMs = 3000;
const unsigned long kPreTareDelayMs = 500;
const unsigned long kAfterCloseSettleMs = 700;
const unsigned long kAfterTrayReturnSettleMs = 900;

const int kHopperClosedAngle = 5;
const int kHopperOpenAngle = 75;

const int kTrayHomeAngle = 10;
const int kTrayDumpAngle = 105;
const unsigned long kTrayMoveMs = 700;
const unsigned long kTrayDumpHoldMs = 1200;

const int kMixerGateClosedAngle = 10;
const int kMixerGateOpenAngle = 95;
const unsigned long kMixerGateMoveMs = 700;

const bool kPumpActiveHigh = true;

struct Recipe {
  char key;
  int id;
  const char *name;
  float solids[4];
  float waterMl;
  float oilMl;
  unsigned long waterPumpMs;
  unsigned long oilPumpMs;
  unsigned long mixerRunMs;
  unsigned long conveyorRunMs;
};

const Recipe kRecipes[] = {
    {'1', 1, "Dairy Cow", {500, 300, 200, 100}, 300, 50, 4000, 1500, 12000, 8000},
    {'2', 2, "Calf Feed", {350, 220, 150, 80}, 220, 35, 3000, 1200, 10000, 7000},
    {'3', 3, "Hen Feed", {250, 180, 90, 40}, 100, 15, 1800, 800, 8000, 6000},
    {'4', 4, "Sheep Feed", {420, 260, 160, 70}, 180, 30, 2600, 1000, 9500, 7000},
};
const size_t kRecipeCount = sizeof(kRecipes) / sizeof(kRecipes[0]);

bool batchRunning = false;
String currentBatchId;
String batchStatus = "idle";
String mixerState = "idle";
int ingredientCount = 0;
float totalIngredientGrams = 0.0f;
float waterMlUsed = 0.0f;
float oilMlUsed = 0.0f;

}  // namespace

String safeToken(String value) {
  value.replace("|", "/");
  value.replace("\n", " ");
  value.replace("\r", " ");
  return value;
}

void sendEvent(const String &eventType, const Recipe *recipe, const String &extra = "") {
  String line = "EVT";
  line += "|device_id=" + String(kDeviceId);
  line += "|event_type=" + eventType;
  line += "|batch_id=" + currentBatchId;
  line += "|batch_status=" + batchStatus;
  line += "|ingredient_count=" + String(ingredientCount);
  line += "|total_ingredient_grams=" + String(totalIngredientGrams, 1);
  line += "|water_ml=" + String(waterMlUsed, 1);
  line += "|oil_ml=" + String(oilMlUsed, 1);
  line += "|mixer_state=" + mixerState;

  if (recipe != nullptr) {
    line += "|recipe_id=" + String(recipe->id);
    line += "|recipe_name=" + String(recipe->name);
  }

  if (extra.length() > 0) {
    line += extra;
  }

  Serial1.println(line);
  Serial.println(line);
}

void setPump(int pin, bool on) {
  digitalWrite(pin, on == kPumpActiveHigh ? HIGH : LOW);
}

void motorForward(int in1, int in2) {
  digitalWrite(in1, HIGH);
  digitalWrite(in2, LOW);
}

void motorStop(int in1, int in2) {
  digitalWrite(in1, LOW);
  digitalWrite(in2, LOW);
}

void allOutputsSafe() {
  for (int i = 0; i < 4; ++i) {
    hopperServos[i].write(kHopperClosedAngle);
  }
  trayServo.write(kTrayHomeAngle);

  if (kUseMixerGateServo) {
    mixerGateServo.write(kMixerGateClosedAngle);
  }

  setPump(kWaterPumpPin, false);
  setPump(kOilPumpPin, false);
  motorStop(kMixerIn1, kMixerIn2);
  motorStop(kConveyorIn1, kConveyorIn2);
}

const Recipe *findRecipe(char key) {
  for (size_t i = 0; i < kRecipeCount; ++i) {
    if (kRecipes[i].key == key) {
      return &kRecipes[i];
    }
  }
  return nullptr;
}

void lcdMessage(const String &line1, const String &line2) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(line1.substring(0, 16));
  lcd.setCursor(0, 1);
  lcd.print(line2.substring(0, 16));
}

void showIdle() {
  lcdMessage("Select Recipe", "1-4 to Start");
}

bool waitForScaleReady(unsigned long timeoutMs) {
  unsigned long start = millis();
  while (!scale.is_ready()) {
    if (millis() - start >= timeoutMs) {
      return false;
    }
    delay(20);
  }
  return true;
}

bool tareScale() {
  if (!waitForScaleReady(kScaleReadyTimeoutMs)) {
    return false;
  }
  delay(kPreTareDelayMs);
  scale.tare(15);
  return true;
}

float readWeight(byte samples = 5) {
  if (!scale.is_ready()) {
    return 0.0f;
  }
  float grams = scale.get_units(samples);
  if (grams < 0.0f) {
    grams = 0.0f;
  }
  return grams;
}

void resetBatchRuntime() {
  batchRunning = false;
  currentBatchId = "";
  batchStatus = "idle";
  mixerState = "idle";
  ingredientCount = 0;
  totalIngredientGrams = 0.0f;
  waterMlUsed = 0.0f;
  oilMlUsed = 0.0f;
}

void faultStop(const Recipe &recipe, const String &note) {
  batchStatus = "fault";
  mixerState = "fault";
  allOutputsSafe();
  sendEvent("fault", &recipe, "|notes=" + safeToken(note));
  lcdMessage("FAULT", note);
  delay(2500);
  resetBatchRuntime();
  showIdle();
}

String makeBatchId(const Recipe &recipe) {
  return "B" + String(recipe.id) + "_" + String(millis());
}

void trayDumpToMixer(const Recipe &recipe, int slot, float grams) {
  sendEvent("tray_dump_start", &recipe,
            "|ingredient_slot=" + String(slot + 1) +
                "|ingredient_name=hopper_" + String(slot + 1) +
                "|ingredient_grams=" + String(grams, 1));

  trayServo.write(kTrayDumpAngle);
  delay(kTrayMoveMs);
  delay(kTrayDumpHoldMs);

  trayServo.write(kTrayHomeAngle);
  delay(kTrayMoveMs);
  delay(kAfterTrayReturnSettleMs);

  sendEvent("tray_dump_complete", &recipe,
            "|ingredient_slot=" + String(slot + 1) +
                "|ingredient_name=hopper_" + String(slot + 1));
}

bool dispenseIngredient(const Recipe &recipe, int slot) {
  const float target = recipe.solids[slot];

  lcdMessage("Hopper " + String(slot + 1), "Target " + String((int)target) + "g");

  if (!tareScale()) {
    faultStop(recipe, "scale tare fail");
    return false;
  }

  sendEvent("ingredient_start", &recipe,
            "|ingredient_slot=" + String(slot + 1) +
                "|ingredient_name=hopper_" + String(slot + 1) +
                "|target_grams=" + String(target, 1));

  hopperServos[slot].write(kHopperOpenAngle);
  sendEvent("hopper_open", &recipe,
            "|ingredient_slot=" + String(slot + 1) +
                "|ingredient_name=hopper_" + String(slot + 1));

  unsigned long start = millis();
  unsigned long lastReport = 0;
  byte stableHits = 0;
  float currentWeight = 0.0f;

  while (millis() - start < kIngredientTimeoutMs) {
    currentWeight = readWeight(3);

    if (currentWeight + kWeightToleranceGrams >= target) {
      stableHits++;
    } else {
      stableHits = 0;
    }

    if (millis() - lastReport >= kWeightReportIntervalMs) {
      lcd.setCursor(0, 1);
      lcd.print("                ");
      lcd.setCursor(0, 1);
      lcd.print(("Wt:" + String(currentWeight, 1) + "g").substring(0, 16));

      sendEvent("weight_update", &recipe,
                "|ingredient_slot=" + String(slot + 1) +
                    "|ingredient_name=hopper_" + String(slot + 1) +
                    "|target_grams=" + String(target, 1) +
                    "|load_cell_grams=" + String(currentWeight, 1));
      lastReport = millis();
    }

    if (stableHits >= kStableHitCountRequired) {
      break;
    }

    delay(kWeightSampleDelayMs);
  }

  hopperServos[slot].write(kHopperClosedAngle);
  sendEvent("hopper_close", &recipe,
            "|ingredient_slot=" + String(slot + 1) +
                "|ingredient_name=hopper_" + String(slot + 1) +
                "|load_cell_grams=" + String(currentWeight, 1));

  if (millis() - start >= kIngredientTimeoutMs) {
    faultStop(recipe, "dispense timeout");
    return false;
  }

  delay(kAfterCloseSettleMs);
  const float finalWeight = readWeight(8);

  ingredientCount++;
  totalIngredientGrams += finalWeight;

  sendEvent("ingredient_complete", &recipe,
            "|ingredient_slot=" + String(slot + 1) +
                "|ingredient_name=hopper_" + String(slot + 1) +
                "|ingredient_grams=" + String(finalWeight, 1) +
                "|load_cell_grams=" + String(finalWeight, 1) +
                "|target_grams=" + String(target, 1));

  trayDumpToMixer(recipe, slot, finalWeight);

  if (!tareScale()) {
    faultStop(recipe, "retare fail");
    return false;
  }

  return true;
}

void runPumpStage(const Recipe &recipe, const String &name, int pin, unsigned long runMs, float amountMl) {
  lcdMessage(name + " Adding", "Please Wait");
  sendEvent("liquid_start", &recipe,
            "|liquid_name=" + safeToken(name) +
                "|planned_ml=" + String(amountMl, 1) +
                "|pump_time_ms=" + String(runMs));

  setPump(pin, true);
  delay(runMs);
  setPump(pin, false);

  if (name == "Water") {
    waterMlUsed = amountMl;
  } else {
    oilMlUsed = amountMl;
  }

  sendEvent("liquid_complete", &recipe,
            "|liquid_name=" + safeToken(name) +
                "|delivered_ml=" + String(amountMl, 1) +
                "|pump_time_ms=" + String(runMs));
}

void runMixer(const Recipe &recipe) {
  mixerState = "mixing";
  lcdMessage("Mixer Running", "Please Wait");
  sendEvent("mixer_start", &recipe, "|mix_time_ms=" + String(recipe.mixerRunMs));

  motorForward(kMixerIn1, kMixerIn2);
  delay(recipe.mixerRunMs);
  motorStop(kMixerIn1, kMixerIn2);

  mixerState = "stopped";
  sendEvent("mixer_stop", &recipe, "|mix_time_ms=" + String(recipe.mixerRunMs));
  delay(1000);
}

void runConveyor(const Recipe &recipe) {
  lcdMessage("Discharging", "To Conveyor");
  sendEvent("discharge_start", &recipe, "|conveyor_time_ms=" + String(recipe.conveyorRunMs));

  if (kUseMixerGateServo) {
    mixerGateServo.write(kMixerGateOpenAngle);
    delay(kMixerGateMoveMs);
    sendEvent("mixer_gate_open", &recipe);
  }

  motorForward(kConveyorIn1, kConveyorIn2);
  sendEvent("conveyor_start", &recipe, "|conveyor_time_ms=" + String(recipe.conveyorRunMs));
  delay(recipe.conveyorRunMs);
  motorStop(kConveyorIn1, kConveyorIn2);
  sendEvent("conveyor_stop", &recipe, "|conveyor_time_ms=" + String(recipe.conveyorRunMs));

  if (kUseMixerGateServo) {
    mixerGateServo.write(kMixerGateClosedAngle);
    delay(kMixerGateMoveMs);
    sendEvent("mixer_gate_close", &recipe);
  }

  sendEvent("discharge_complete", &recipe);
}

void executeRecipe(const Recipe &recipe) {
  batchRunning = true;
  currentBatchId = makeBatchId(recipe);
  batchStatus = "running";
  mixerState = "idle";
  ingredientCount = 0;
  totalIngredientGrams = 0.0f;
  waterMlUsed = 0.0f;
  oilMlUsed = 0.0f;

  lcdMessage("Recipe " + String(recipe.id), recipe.name);
  delay(1200);

  sendEvent("recipe_selected", &recipe, "|keypad_signal=" + String(recipe.key));
  sendEvent("batch_start", &recipe);

  for (int i = 0; i < 4; ++i) {
    if (!dispenseIngredient(recipe, i)) {
      return;
    }
  }

  sendEvent("all_solids_complete", &recipe);

  runPumpStage(recipe, "Water", kWaterPumpPin, recipe.waterPumpMs, recipe.waterMl);
  runPumpStage(recipe, "Oil", kOilPumpPin, recipe.oilPumpMs, recipe.oilMl);
  runMixer(recipe);
  runConveyor(recipe);

  batchStatus = "complete";
  mixerState = "complete";
  sendEvent("batch_complete", &recipe);

  lcdMessage("Batch Complete", recipe.name);
  delay(2500);

  allOutputsSafe();
  resetBatchRuntime();
  showIdle();
}

void setup() {
  Serial.begin(115200);
  Serial1.begin(kEspBaudRate);

  lcd.begin(16, 2);

  for (int i = 0; i < 4; ++i) {
    hopperServos[i].attach(kHopperServoPins[i]);
  }
  trayServo.attach(kTrayServoPin);

  if (kUseMixerGateServo) {
    mixerGateServo.attach(kMixerGateServoPin);
  }

  pinMode(kWaterPumpPin, OUTPUT);
  pinMode(kOilPumpPin, OUTPUT);
  pinMode(kMixerIn1, OUTPUT);
  pinMode(kMixerIn2, OUTPUT);
  pinMode(kConveyorIn1, OUTPUT);
  pinMode(kConveyorIn2, OUTPUT);

  allOutputsSafe();

  scale.begin(kHxDoutPin, kHxSckPin);
  scale.set_scale(kScaleCalibrationFactor);

  lcdMessage("System Init", "Load Cell...");
  if (!tareScale()) {
    lcdMessage("Scale Error", "Check HX711");
    sendEvent("fault", nullptr, "|notes=initial_scale_fail");
  }

  showIdle();
}

void loop() {
  if (batchRunning) {
    return;
  }

  char key = keypad.getKey();
  if (!key) {
    return;
  }

  const Recipe *recipe = findRecipe(key);
  if (recipe == nullptr) {
    lcdMessage("Invalid Key", String(key));
    delay(800);
    showIdle();
    return;
  }

  lcdMessage("Selected", recipe->name);
  delay(800);
  executeRecipe(*recipe);
}
