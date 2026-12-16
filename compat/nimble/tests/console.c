// SPDX-License-Identifier: BSD-2-Clause
/*
 * The example's serial console, where a person types a passkey on the ESP32's UART. It is
 * FreeRTOS and a UART driver, and nobody is asked for a passkey here: these stand in.
 */
int scli_init(void);
int scli_receive_key(int *key);

int scli_init(void)
{
	return 0;
}

int scli_receive_key(int *key)
{
	(void)key;
	return 0;
}
