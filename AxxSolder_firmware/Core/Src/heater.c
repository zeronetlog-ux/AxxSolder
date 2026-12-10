#include "heater.h"
#include "main.h"
#include "util.h"

extern TIM_HandleTypeDef htim1;
extern ADC_HandleTypeDef hadc2;

#define POWER_CONVERSION_FACTOR  0.123f
/* 30 us on the 500-count, 20 kHz PWM period. The shunt amplifier output has an
 * RC rise of a few microseconds (see photos/current_measurement.png), so the
 * ADC must not sample right after the gate goes high: a reading taken on the
 * ramp is low, and the duty derived from it would overdrive the heater. The
 * trigger is therefore 18 us in, leaving 12 us before the pulse ends. */
#define FIXED_MEASURE_DUTY       300u
#define MEASURE_TRIGGER_DUTY     180u

/* RAW ADC from current measurement */
uint16_t adc2_dma_buffer[2]; // [0] = channel 2, [1] = channel 10
uint16_t current_raw = 0;
uint16_t current_leak = 0;

volatile uint8_t current_measurement_requested = 0;
volatile uint8_t current_measurement_done = 1;

/* Sets the duty cycle of timer controlling the heater */
void heater_set_duty(uint16_t dutycycle){
	__HAL_TIM_SET_COMPARE(&htim1, TIM_CHANNEL_3, dutycycle);
	__HAL_TIM_SET_COMPARE(&htim1, TIM_CHANNEL_1, (uint16_t)(dutycycle * 0.3f));
}

/* Disable the duty cycle of timer controlling the heater PWM*/
void heater_off(void){
	heater_set_duty(0);
}

/* Update the duty cycle of timer controlling the heater PWM.
 *
 * The heater current is sampled through the 5 mOhm shunt on every measurement
 * pulse, with the MOSFET fully on, so it is V_bus / R_tip. Deriving the duty
 * from that reading keeps the real power on target for every cartridge (C115,
 * C210 and C245 differ in resistance) and as the tip heats up. The fixed
 * factor in the fallback only matches one particular resistance, which made a
 * higher-resistance tip (e.g. C210) deliver well below its wattage limit. */
void heater_update_pwm(void){
	if (sensor_values.bus_voltage <= 0.0f) {
		sensor_values.heater_power_w = 0.0f;
		return;
	}

	float i_on = sensor_values.heater_current;
	float duty_cycle;

	if ((flash_values.current_measurement == 1) && (i_on > 0.05f)) {
		/* P = V_bus * I_on * duty, so the duty that delivers the requested
		 * share of max_power_watt is max_power_watt * (requested / full) /
		 * (V_bus * I_on). requested_power and PID_MAX_OUTPUT share the same
		 * 0..500 scale as the timer period. */
		duty_cycle = (sensor_values.max_power_watt * sensor_values.requested_power) /
		             (sensor_values.bus_voltage * i_on);
	}
	else {
		/* No usable current reading (measurement disabled or no tip): keep
		 * the original fixed-resistance mapping. */
		float current = (sensor_values.max_power_watt * POWER_CONVERSION_FACTOR) /
		                sensor_values.bus_voltage;
		duty_cycle = sensor_values.requested_power * current;
	}

	duty_cycle = clamp(duty_cycle, 0.0f, PID_MAX_OUTPUT);
	heater_set_duty(duty_cycle);

	/* What the tip actually gets: the measured on-state current times the
	 * clamped duty. This is the value shown on the graph - with a weak supply
	 * (say 20 V/4 A) the duty can sit at 100 % while the real power stays at
	 * 80 W, instead of the 130 W the requested budget would suggest. */
	if ((flash_values.current_measurement == 1) && (i_on > 0.05f)) {
		sensor_values.heater_power_w = sensor_values.bus_voltage * i_on *
		                              (duty_cycle / PID_MAX_OUTPUT);
	}
	else {
		sensor_values.heater_power_w = sensor_values.max_power_watt *
		                              (sensor_values.requested_power / PID_MAX_OUTPUT);
	}
}

/* Begin a one-shot current measurement: set FIXED_MEASURE_DUTY,
 * force timer update so the new duty takes effect immediately, then
 * arm the measurement flags. The CH1 compare is moved to
 * MEASURE_TRIGGER_DUTY so the ADC is started after the shunt
 * amplifier has settled, not on its rising edge.
 * Caller is responsible for rate-limiting and for ensuring the
 * thermocouple sample is idle. */
void heater_start_current_measurement(void) {
	heater_set_duty(FIXED_MEASURE_DUTY);
	__HAL_TIM_SET_COMPARE(&htim1, TIM_CHANNEL_1, MEASURE_TRIGGER_DUTY);
	// Force the timer to update immediately so that the new value takes effect immediately
	htim1.Instance->EGR |= TIM_EGR_UG;  // Apply duty cycle immediately

	current_measurement_done = 0;
	current_measurement_requested = 1; // Measurement needs to be performed
}

bool heater_current_measurement_in_progress(void) {
    return current_measurement_done == 0;
}

/* ------------------------------------------------------------------ */
/* ISR entry points                                                   */
/* ------------------------------------------------------------------ */

/* Timer Callbacks */
void heater_isr_pwm_ch1_pulse_finished(void) {
	if (current_measurement_requested == 1 && current_measurement_done == 0)
	{
		uint32_t duty_now = __HAL_TIM_GET_COMPARE(&htim1, TIM_CHANNEL_3);

		if ( duty_now == FIXED_MEASURE_DUTY )
		{   // check: is the level high on HEATER_Pin (CH3)
			if ( (HAL_GPIO_ReadPin(HEATER_GPIO_Port, HEATER_Pin) == GPIO_PIN_SET) )
			{
				//HAL_GPIO_WritePin(USR_1_GPIO_Port, USR_1_Pin, GPIO_PIN_SET);
				current_measurement_requested = 0;

				HAL_ADC_Start_DMA(&hadc2, (uint32_t*)adc2_dma_buffer, 2);
			}
		}
	}
}

void heater_isr_current_complete(void) {
	if (current_measurement_done == 0)
	{
		current_measurement_done = 1;

		current_leak = adc2_dma_buffer[0];  // channel 2
		current_raw  = adc2_dma_buffer[1];  // channel 10

		sensor_values.leak_current = current_leak;

		heater_update_pwm();
	}
}
