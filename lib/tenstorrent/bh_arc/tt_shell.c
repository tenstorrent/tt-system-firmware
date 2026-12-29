/*
 * Copyright (c) 2025 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>

#include <tenstorrent/bh_power.h>
#ifdef CONFIG_TT_MSGQUEUE
#include <tenstorrent/msgqueue.h>
#include <tenstorrent/smc_msg.h>
#endif

#include "telemetry.h"
#include "smbus_target.h"
#include "asic_state.h"

LOG_MODULE_REGISTER(tt_shell, CONFIG_LOG_DEFAULT_LEVEL);

static int parse_u32_arg(const char *arg, uint32_t *value)
{
	char *endptr;
	unsigned long parsed;

	errno = 0;
	parsed = strtoul(arg, &endptr, 0);
	if (errno != 0 || endptr == arg || *endptr != '\0' || parsed > UINT32_MAX) {
		return -EINVAL;
	}

	*value = (uint32_t)parsed;
	return 0;
}

static int l2cpu_enable_handler(const struct shell *sh, size_t argc, char **argv)
{
	bool on = false;

	if (strcmp(argv[1], "off") == 0) {
		on = false;

	} else if (strcmp(argv[1], "on") == 0) {
		on = true;
	} else {
		shell_error(sh, "Invalid L2CPU power setting");

		return -EINVAL;
	}

	int ret = bh_power_state_set(BH_POWER_DOMAIN_L2CPU, on);

	if (ret != 0) {
		shell_error(sh, "Failure to set L2CPU power setting %u", on);
		return ret;
	}
	shell_print(sh, "OK");
	return 0;
}

static int tensix_enable_handler(const struct shell *sh, size_t argc, char **argv)
{
	bool on = false;

	if (strcmp(argv[1], "off") == 0) {
		on = false;

	} else if (strcmp(argv[1], "on") == 0) {
		on = true;
	} else {
		shell_error(sh, "Invalid tensix power setting");

		return -EINVAL;
	}

	int ret = bh_power_state_set(BH_POWER_DOMAIN_TENSIX, on);

	if (ret != 0) {
		shell_error(sh, "Failure to set tensix power setting %u", on);
		return ret;
	}
	shell_print(sh, "OK");
	return 0;
}

static int mrisc_power_handler(const struct shell *sh, size_t argc, char **argv)
{
	bool on = false;

	if (strcmp(argv[1], "off") == 0) {
		on = false;

	} else if (strcmp(argv[1], "on") == 0) {
		on = true;
	} else {
		shell_error(sh, "Invalid MRISC power setting");

		return -EINVAL;
	}

	int ret = bh_power_state_set(BH_POWER_DOMAIN_MRISC, on);

	if (ret != 0) {
		shell_error(sh, "Failure to set MRISC power setting %u", on);
		return ret;
	}
	shell_print(sh, "OK");
	return 0;
}

static int asic_state_handler(const struct shell *sh, size_t argc, char **argv)
{
	if (argc == 2U) {
		AsicState state = (AsicState)atoi(argv[1]);

		if (state == A0State || state == A3State) {
			set_asic_state(state);
			shell_print(sh, "OK");
		} else {
			shell_error(sh, "Invalid ASIC State");
			return -EINVAL;
		}
	} else {
		shell_print(sh, "ASIC State: %u", get_asic_state());
	}

	return 0;
}

static int telem_handler(const struct shell *sh, size_t argc, char **argv)
{
	int32_t idx = atoi(argv[1]);
	char fmt;
	uint32_t value;

	if (argc == 3 && (strlen(argv[2]) != 1U)) {
		shell_error(sh, "Invalid format");
		return -EINVAL;
	}
	if (argc == 2) {
		fmt = 'x';
	} else {
		fmt = argv[2][0];
	}

	if (!GetTelemetryTagValid(idx)) {
		shell_error(sh, "Invalid telemetry tag");
		return -EINVAL;
	}

	value = GetTelemetryTag(idx);

	if (fmt == 'x') {
		shell_print(sh, "0x%08X", value);
	} else if (fmt == 'f') {
		shell_print(sh, "%lf", (double)ConvertTelemetryToFloat(value));
	} else if (fmt == 'd') {
		shell_print(sh, "%d", value);
	} else {
		shell_error(sh, "Invalid format");
		return -EINVAL;
	}

	return 0;
}

#ifdef CONFIG_TT_MSGQUEUE
static int msg_handler(const struct shell *sh, size_t argc, char **argv)
{
	union request request = {0};
	struct response response = {0};
	uint32_t parsed;
	int ret;

	for (size_t i = 1; i < argc; ++i) {
		ret = parse_u32_arg(argv[i], &parsed);
		if (ret != 0) {
			shell_error(sh, "Invalid u32 value: %s", argv[i]);
			return ret;
		}

		request.data[i - 1U] = parsed;
	}

	ret = msgqueue_request_push(0, &request);
	if (ret != 0) {
		shell_error(sh, "Failed to queue request (%d)", ret);
		return ret;
	}

	process_message_queues();

	ret = msgqueue_response_pop(0, &response);
	if (ret != 0) {
		shell_error(sh, "Failed to read response (%d)", ret);
		return ret;
	}

	for (size_t i = 0; i < RESPONSE_MSG_LEN; ++i) {
		shell_print(sh, "rsp[%u] = 0x%08x", (unsigned int)i, response.data[i]);
	}

	return 0;
}

/* Exchange one counter request and leave the reply in *response. */
static int counter_msg_exchange(const struct shell *sh, uint8_t command, uint32_t bank,
				uint32_t index_or_mask, struct response *response)
{
	union request request = {0};
	int ret;

	request.counter.command_code = TT_SMC_MSG_COUNTER;
	request.counter.command = command;
	request.counter.counter_bank = bank;
	if (command == COUNTER_CMD_GET) {
		request.counter.bank_index = index_or_mask;
	} else {
		request.counter.mask = index_or_mask;
	}

	ret = msgqueue_request_push(0, &request);
	if (ret != 0) {
		shell_error(sh, "Failed to queue request (%d)", ret);
		return ret;
	}

	process_message_queues();

	ret = msgqueue_response_pop(0, response);
	if (ret != 0) {
		shell_error(sh, "Failed to read response (%d)", ret);
		return ret;
	}

	if (response->data[0] != 0) {
		shell_error(sh, "Counter request rejected (status %u)", response->data[0]);
		return -EINVAL;
	}

	return 0;
}

/* Print one counter as a plain decimal value, rather than the full response dump of `tt msg`. */
static int counter_get_handler(const struct shell *sh, size_t argc, char **argv)
{
	struct response response = {0};
	uint32_t bank, index;
	int ret;

	ARG_UNUSED(argc);

	if (parse_u32_arg(argv[1], &bank) != 0 || parse_u32_arg(argv[2], &index) != 0) {
		shell_error(sh, "Invalid u32 value");
		return -EINVAL;
	}

	ret = counter_msg_exchange(sh, COUNTER_CMD_GET, bank, index, &response);
	if (ret != 0) {
		return ret;
	}

	shell_print(sh, "%u", response.data[2]);

	return 0;
}

static int counter_clear_handler(const struct shell *sh, size_t argc, char **argv)
{
	struct response response = {0};
	uint32_t bank, mask;
	int ret;

	ARG_UNUSED(argc);

	if (parse_u32_arg(argv[1], &bank) != 0 || parse_u32_arg(argv[2], &mask) != 0) {
		shell_error(sh, "Invalid u32 value");
		return -EINVAL;
	}

	ret = counter_msg_exchange(sh, COUNTER_CMD_CLEAR, bank, mask, &response);
	if (ret != 0) {
		return ret;
	}

	return 0;
}
#endif

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_tt_commands, SHELL_CMD_ARG(mrisc_power, NULL, "[off|on]", mrisc_power_handler, 2, 0),
	SHELL_CMD_ARG(tensix_power, NULL, "[off|on]", tensix_enable_handler, 2, 0),
	SHELL_CMD_ARG(l2cpu_power, NULL, "[off|on]", l2cpu_enable_handler, 2, 0),
	SHELL_CMD_ARG(asic_state, NULL, "[|0|3]", asic_state_handler, 1, 1),
	SHELL_CMD_ARG(telem, NULL, "<Telemetry Index> [|x|f|d]", telem_handler, 2, 1),
#ifdef CONFIG_TT_MSGQUEUE
	SHELL_CMD_ARG(msg, NULL, "<cmd> [data1 ... data7]", msg_handler, 2, 7),
	SHELL_CMD_ARG(counter, NULL, "<bank> <index>", counter_get_handler, 3, 0),
	SHELL_CMD_ARG(counter_clr, NULL, "<bank> <mask>", counter_clear_handler, 3, 0),
#endif
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(tt, &sub_tt_commands, "Tensorrent commands", NULL);
