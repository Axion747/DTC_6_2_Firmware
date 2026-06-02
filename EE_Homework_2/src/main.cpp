#include <Arduino.h>
const int clk_a = 17;
const int d_a = 18;
const int rst_a = 19;
const int clk_b = 21;
const int d_b = 23;
const int rst_b = 22;

// delay between LEDs in microseconds (default of 1 second)
uint32_t delay_time_us = 2250;

void reset_matrix(){
  digitalWrite(rst_a, HIGH);  digitalWrite(rst_a, LOW);
  delayMicroseconds(10);
  digitalWrite(rst_b, HIGH);   digitalWrite(rst_b, LOW);
  delayMicroseconds(10);
}

void shift_one_bit_a(uint8_t d){
  // shifts one bit, d, into register A
  if (d == 1){
    digitalWrite(d_a, HIGH);
  }
  else{
    digitalWrite(d_a, LOW);
  }
  delayMicroseconds(10);
  digitalWrite(clk_a, HIGH);
  delayMicroseconds(10);
  digitalWrite(clk_a, LOW);
  delayMicroseconds(10);
  digitalWrite(d_b, 0);
  delayMicroseconds(10);
}

void shift_one_bit_b(uint8_t d){
  // shifts one bit, d, into register B
  if (d == 1){
    digitalWrite(d_b, HIGH);
  }
  else{
    digitalWrite(d_b, LOW);
  }
  delayMicroseconds(10);
  digitalWrite(clk_b, HIGH);
  delayMicroseconds(10);
  digitalWrite(clk_b, LOW);
  delayMicroseconds(10);
  digitalWrite(d_b, 0);
  delayMicroseconds(10);
}

void check_input(){
  while(Serial.available() > 0){
    delay_time_us = Serial.parseInt();
    Serial.println(delay_time_us);
  }
}

void setup(){
  // initialize pins write default values to all output pins reset the matrix
  Serial.begin(115200);
  pinMode(clk_a, OUTPUT);
  pinMode(d_a, OUTPUT);
  pinMode(rst_a, OUTPUT);
  digitalWrite(rst_a, HIGH);
  pinMode(clk_b, OUTPUT);
  pinMode(d_b, OUTPUT);
  pinMode(rst_b, OUTPUT);
  digitalWrite(rst_b, HIGH);
  reset_matrix();
}

void loop() {
  for (int row = 0; row < 3; row++) {
    for (int col = 0; col < 3; col++) {
      reset_matrix();
      shift_one_bit_a(row == 0 ? 0 : 1);
      shift_one_bit_a(row == 1 ? 0 : 1);
      shift_one_bit_a(row == 2 ? 0 : 1);
      shift_one_bit_b(col == 0 ? 1 : 0);
      shift_one_bit_b(col == 1 ? 1 : 0);
      shift_one_bit_b(col == 2 ? 1 : 0);
      delayMicroseconds(delay_time_us);
    }
  }
}








#include <Arduino.h>

// GPIO Pins
const int clk_a = 17;
const int d_a   = 18;
const int rst_a = 19;
const int clk_b = 21;
const int d_b   = 23;
const int rst_b = 22;

// 2D array to hold the custom pattern (given from instructions)
uint8_t mat[3][3] = {
  {1,0,0},
  {0,1,1},
  {1,0,1}
};

// row indexing for shifting into shift register
volatile uint8_t current_row = 0;
volatile bool usePatternA = true;

// hardware Timer mutex initialization
hw_timer_t *timer = NULL;
portMUX_TYPE timer_mux = portMUX_INITIALIZER_UNLOCKED;

void reset_matrix() {
  digitalWrite(rst_a, HIGH); digitalWrite(rst_a, LOW);
  delayMicroseconds(10);
  digitalWrite(rst_b, HIGH); digitalWrite(rst_b, LOW);
  delayMicroseconds(10);
}

void shift_one_bit_a(uint8_t d) {
  digitalWrite(d_a, d ? HIGH : LOW);
  delayMicroseconds(10);
  digitalWrite(clk_a, HIGH);
  delayMicroseconds(10);
  digitalWrite(clk_a, LOW);
  delayMicroseconds(10);
}

void shift_one_bit_b(uint8_t d) {
  digitalWrite(d_b, d ? HIGH : LOW);
  delayMicroseconds(10);
  digitalWrite(clk_b, HIGH);
  delayMicroseconds(10);
  digitalWrite(clk_b, LOW);
  delayMicroseconds(10);
}

// function initialization set by instructions
void IRAM_ATTR animation_handler() {
  portENTER_CRITICAL_ISR(&timer_mux);
  reset_matrix();

  // set row lines 
  for (uint8_t r = 0; r < 3; r++) {
    shift_one_bit_a(r == current_row ? 0 : 1);
  }

  // set columns for current row
  for (uint8_t col = 0; col < 3; col++) {
    shift_one_bit_b(mat[current_row][col] ? 1 : 0);
  }

  // advance to next row, resets after the third
  current_row++;
  if (current_row >= 3) current_row = 0;

  portEXIT_CRITICAL_ISR(&timer_mux);
}

// pattern update function
void update_mat(uint8_t *cols, uint8_t num_rows, uint8_t num_cols) {
  // iterate over each row (from top: i=0 to bottom: i=num_rows-1)
  for (int i = 0; i < num_rows; i++) {
    for (int j = 0; j < num_cols; j++) {
      // lights row from the bottom up
      mat[i][j] = (i >= num_rows - cols[j]) ? 1 : 0;
    }
  }
}


void setup() {
  pinMode(clk_a, OUTPUT); 
  pinMode(d_a, OUTPUT); 
  pinMode(rst_a, OUTPUT);
  digitalWrite(rst_a, HIGH);
  pinMode(clk_b, OUTPUT); 
  pinMode(d_b, OUTPUT); 
  pinMode(rst_b, OUTPUT);
  digitalWrite(rst_b, HIGH);
  reset_matrix();

  // Timer initializations
  timer = timerBegin(0, 80, true);
  timerAttachInterrupt(timer, &animation_handler, true);
  timerAlarmWrite(timer, 1500, true);
  timerAlarmEnable(timer);
}

void loop() {
  static uint8_t cols[3];
  cols[0] = 1; cols[1] = 2; cols[2] = 1;
  update_mat(cols, 3, 3);
  delay(1000);
  cols[0] = 2; cols[1] = 1; cols[2] = 3;
  update_mat(cols, 3, 3);
  delay(1000);
}
