/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <libpldm/base.h>

#include <stddef.h>
#include <stdint.h>

#include "pldm_base.h"
#ifdef CONFIG_TT_PMCI_PLDM_FW_UPDATE
#include <libpldm/firmware_update.h>

#include "pldm_fw_update.h"
#endif

#define RESP_BUF_PAYLOAD_MAX 64U

/*
 * Whether type 5 is offered: built in, and the firmware device started. The fw_update_bad_uuid
 * scenario builds it with a UUID that only fails at runtime (FWU_INIT_FAILS).
 */
#if defined(CONFIG_TT_PMCI_PLDM_FW_UPDATE) && !defined(FWU_INIT_FAILS)
#define FWU_OFFERED 1
#else
#define FWU_OFFERED 0
#endif

static struct pldm_header_info base_req_hdr(uint8_t instance, uint8_t command)
{
	return (struct pldm_header_info){
		.msg_type = PLDM_REQUEST,
		.instance = instance,
		.pldm_type = PLDM_BASE,
		.command = command,
	};
}

static void assert_response_header(const struct pldm_msg *resp_msg, uint8_t instance,
				   uint8_t command)
{
	struct pldm_header_info hdr;
	int rc;

	rc = unpack_pldm_header(&resp_msg->hdr, &hdr);
	zassert_equal(rc, PLDM_SUCCESS);
	zassert_equal(hdr.msg_type, PLDM_RESPONSE);
	zassert_equal(hdr.instance, instance);
	zassert_equal(hdr.pldm_type, PLDM_BASE);
	zassert_equal(hdr.command, command);
}

/**
 * @brief Verify GetTID returns the terminus ID on success.
 * @details Builds a GetTID response for TID 0x2A and checks the completion code and returned TID
 * match.
 * @ingroup tests_pldm_base
 */
ZTEST(pldm_base, test_get_tid_success)
{
	PLDM_MSG_BUFFER(req_buf, PLDM_GET_TID_REQ_BYTES);
	PLDM_MSG_BUFFER(resp_buf, RESP_BUF_PAYLOAD_MAX);
	struct pldm_msg *req_msg = (struct pldm_msg *)req_buf;
	struct pldm_msg *resp_msg = (struct pldm_msg *)resp_buf;
	const uint8_t instance = 7U;
	struct pldm_header_info req_hdr = base_req_hdr(instance, PLDM_GET_TID);
	uint8_t tid = 0x2aU;
	uint8_t cc;
	uint8_t resp_tid;
	size_t resp_pldm_len;
	int rc;

	rc = encode_get_tid_req(instance, req_msg);
	zassert_equal(rc, PLDM_SUCCESS);

	rc = pldm_base_build_response(&tid, NULL, &req_hdr, req_msg, PLDM_GET_TID_REQ_BYTES,
				      resp_msg, &resp_pldm_len);
	zassert_equal(rc, 0);
	zassert_equal(resp_pldm_len, sizeof(struct pldm_msg_hdr) + PLDM_GET_TID_RESP_BYTES);

	assert_response_header(resp_msg, instance, PLDM_GET_TID);

	rc = decode_get_tid_resp(resp_msg, resp_pldm_len - sizeof(struct pldm_msg_hdr), &cc,
				 &resp_tid);
	zassert_equal(rc, PLDM_SUCCESS);
	zassert_equal(cc, PLDM_SUCCESS);
	zassert_equal(resp_tid, tid);
}

/**
 * @brief Verify SetTID sets the terminus ID on success.
 * @details Builds a SetTID response for TID 0x3C and checks the stored TID is updated and the
 * response succeeds.
 * @ingroup tests_pldm_base
 */
ZTEST(pldm_base, test_set_tid_success)
{
	PLDM_MSG_BUFFER(req_buf, PLDM_SET_TID_REQ_BYTES);
	PLDM_MSG_BUFFER(resp_buf, RESP_BUF_PAYLOAD_MAX);
	struct pldm_msg *req_msg = (struct pldm_msg *)req_buf;
	struct pldm_msg *resp_msg = (struct pldm_msg *)resp_buf;
	const uint8_t instance = 8U;
	const uint8_t new_tid = 0x3cU;
	struct pldm_header_info req_hdr = base_req_hdr(instance, PLDM_SET_TID);
	uint8_t tid = 1U;
	size_t resp_pldm_len;
	int rc;

	rc = encode_set_tid_req(instance, new_tid, req_msg);
	zassert_equal(rc, PLDM_SUCCESS);

	rc = pldm_base_build_response(&tid, NULL, &req_hdr, req_msg, PLDM_SET_TID_REQ_BYTES,
				      resp_msg, &resp_pldm_len);
	zassert_equal(rc, 0);
	zassert_equal(tid, new_tid);
	zassert_equal(resp_pldm_len, sizeof(struct pldm_msg_hdr) + 1U);

	assert_response_header(resp_msg, instance, PLDM_SET_TID);
	zassert_equal(resp_msg->payload[0], PLDM_SUCCESS);
}

/**
 * @brief Verify SetTID rejects a reserved TID.
 * @details Sends SetTID with reserved TID 0x00 and checks it returns INVALID_DATA and the stored
 * TID is unchanged.
 * @ingroup tests_pldm_base
 */
ZTEST(pldm_base, test_set_tid_rejects_reserved_tid)
{
	PLDM_MSG_BUFFER(req_buf, PLDM_SET_TID_REQ_BYTES);
	PLDM_MSG_BUFFER(resp_buf, RESP_BUF_PAYLOAD_MAX);
	struct pldm_msg *req_msg = (struct pldm_msg *)req_buf;
	struct pldm_msg *resp_msg = (struct pldm_msg *)resp_buf;
	const uint8_t instance = 9U;
	struct pldm_header_info req_hdr = base_req_hdr(instance, PLDM_SET_TID);
	uint8_t tid = 0x21U;
	size_t resp_pldm_len;
	int rc;

	rc = encode_pldm_header_only(PLDM_REQUEST, instance, PLDM_BASE, PLDM_SET_TID, req_msg);
	zassert_equal(rc, PLDM_SUCCESS);
	req_msg->payload[0] = 0x00U;

	rc = pldm_base_build_response(&tid, NULL, &req_hdr, req_msg, PLDM_SET_TID_REQ_BYTES,
				      resp_msg, &resp_pldm_len);
	zassert_equal(rc, 0);
	zassert_equal(tid, 0x21U);
	zassert_equal(resp_pldm_len, sizeof(struct pldm_msg_hdr) + 1U);

	assert_response_header(resp_msg, instance, PLDM_SET_TID);
	zassert_equal(resp_msg->payload[0], PLDM_ERROR_INVALID_DATA);
}

/**
 * @brief Verify SetTID rejects an invalid length.
 * @details Sends SetTID with no payload and checks it returns INVALID_LENGTH and the stored TID is
 * unchanged.
 * @ingroup tests_pldm_base
 */
ZTEST(pldm_base, test_set_tid_rejects_invalid_length)
{
	PLDM_MSG_BUFFER(req_buf, PLDM_SET_TID_REQ_BYTES);
	PLDM_MSG_BUFFER(resp_buf, RESP_BUF_PAYLOAD_MAX);
	struct pldm_msg *req_msg = (struct pldm_msg *)req_buf;
	struct pldm_msg *resp_msg = (struct pldm_msg *)resp_buf;
	const uint8_t instance = 10U;
	struct pldm_header_info req_hdr = base_req_hdr(instance, PLDM_SET_TID);
	uint8_t tid = 0x21U;
	size_t resp_pldm_len;
	int rc;

	rc = encode_set_tid_req(instance, 0x3cU, req_msg);
	zassert_equal(rc, PLDM_SUCCESS);

	rc = pldm_base_build_response(&tid, NULL, &req_hdr, req_msg, 0U, resp_msg, &resp_pldm_len);
	zassert_equal(rc, 0);
	zassert_equal(tid, 0x21U);
	zassert_equal(resp_pldm_len, sizeof(struct pldm_msg_hdr) + 1U);

	assert_response_header(resp_msg, instance, PLDM_SET_TID);
	zassert_equal(resp_msg->payload[0], PLDM_ERROR_INVALID_LENGTH);
}

/**
 * @brief Verify GetPLDMCommands returns the base command set.
 * @details Builds a GetPLDMCommands response for the base type and checks GetTID, SetTID,
 * GetPLDMVersion, GetPLDMTypes and GetPLDMCommands are supported.
 * @ingroup tests_pldm_base
 */
ZTEST(pldm_base, test_get_commands_base)
{
	PLDM_MSG_BUFFER(req_buf, PLDM_GET_COMMANDS_REQ_BYTES);
	PLDM_MSG_BUFFER(resp_buf, RESP_BUF_PAYLOAD_MAX);
	struct pldm_msg *req_msg = (struct pldm_msg *)req_buf;
	struct pldm_msg *resp_msg = (struct pldm_msg *)resp_buf;
	const uint8_t instance = 10U;
	const ver32_t version = {0};
	struct pldm_header_info req_hdr = base_req_hdr(instance, PLDM_GET_PLDM_COMMANDS);
	bitfield8_t commands[PLDM_MAX_CMDS_PER_TYPE / 8] = {0};
	uint8_t cc;
	size_t resp_pldm_len;
	int rc;

	rc = encode_get_commands_req(instance, PLDM_BASE, version, req_msg);
	zassert_equal(rc, PLDM_SUCCESS);

	rc = pldm_base_build_response(&cc, NULL, &req_hdr, req_msg, PLDM_GET_COMMANDS_REQ_BYTES,
				      resp_msg, &resp_pldm_len);
	zassert_equal(rc, 0);
	zassert_equal(resp_pldm_len, sizeof(struct pldm_msg_hdr) + PLDM_GET_COMMANDS_RESP_BYTES);

	assert_response_header(resp_msg, instance, PLDM_GET_PLDM_COMMANDS);

	rc = decode_get_commands_resp(resp_msg, resp_pldm_len - sizeof(struct pldm_msg_hdr), &cc,
				      commands);
	zassert_equal(rc, PLDM_SUCCESS);
	zassert_equal(cc, PLDM_SUCCESS);
	zassert_true((commands[0].byte & BIT(PLDM_GET_TID)) != 0U);
	zassert_true((commands[0].byte & BIT(PLDM_SET_TID)) != 0U);
	zassert_true((commands[0].byte & BIT(PLDM_GET_PLDM_VERSION)) != 0U);
	zassert_true((commands[0].byte & BIT(PLDM_GET_PLDM_TYPES)) != 0U);
	zassert_true((commands[0].byte & BIT(PLDM_GET_PLDM_COMMANDS)) != 0U);
}

/**
 * @brief Verify GetPLDMCommands rejects an invalid type.
 * @details Asks for commands of the SMBIOS type, which this handler does not implement, and checks
 * it returns the invalid-type-in-request-data error.
 * @ingroup tests_pldm_base
 */
ZTEST(pldm_base, test_get_commands_rejects_invalid_type)
{
	PLDM_MSG_BUFFER(req_buf, PLDM_GET_COMMANDS_REQ_BYTES);
	PLDM_MSG_BUFFER(resp_buf, RESP_BUF_PAYLOAD_MAX);
	struct pldm_msg *req_msg = (struct pldm_msg *)req_buf;
	struct pldm_msg *resp_msg = (struct pldm_msg *)resp_buf;
	const uint8_t instance = 14U;
	const ver32_t version = {0};
	struct pldm_header_info req_hdr = base_req_hdr(instance, PLDM_GET_PLDM_COMMANDS);
	uint8_t tid = 0x2aU;
	size_t resp_pldm_len;
	int rc;

	rc = encode_get_commands_req(instance, PLDM_SMBIOS, version, req_msg);
	zassert_equal(rc, PLDM_SUCCESS);

	rc = pldm_base_build_response(&tid, NULL, &req_hdr, req_msg, PLDM_GET_COMMANDS_REQ_BYTES,
				      resp_msg, &resp_pldm_len);
	zassert_equal(rc, 0);
	zassert_equal(resp_pldm_len, sizeof(struct pldm_msg_hdr) + 1U);

	assert_response_header(resp_msg, instance, PLDM_GET_PLDM_COMMANDS);
	zassert_equal(resp_msg->payload[0],
		      PLDM_GET_PLDM_COMMANDS_INVALID_PLDM_TYPE_IN_REQUEST_DATA);
}

/**
 * @brief Verify GetPLDMTypes returns the base types on success.
 * @details Builds a GetPLDMTypes response and checks the base type bit is set.
 * @ingroup tests_pldm_base
 */
ZTEST(pldm_base, test_get_types_base_success)
{
	PLDM_MSG_BUFFER(req_buf, PLDM_GET_TYPES_REQ_BYTES);
	PLDM_MSG_BUFFER(resp_buf, RESP_BUF_PAYLOAD_MAX);
	struct pldm_msg *req_msg = (struct pldm_msg *)req_buf;
	struct pldm_msg *resp_msg = (struct pldm_msg *)resp_buf;
	const uint8_t instance = 11U;
	struct pldm_header_info req_hdr = base_req_hdr(instance, PLDM_GET_PLDM_TYPES);
	struct pldm_base_get_pldm_types_resp types_resp = {0};
	uint8_t tid = 0x2aU;
	size_t resp_pldm_len;
	int rc;

	rc = encode_get_types_req(instance, req_msg);
	zassert_equal(rc, PLDM_SUCCESS);

	rc = pldm_base_build_response(&tid, NULL, &req_hdr, req_msg, PLDM_GET_TYPES_REQ_BYTES,
				      resp_msg, &resp_pldm_len);
	zassert_equal(rc, 0);
	zassert_equal(resp_pldm_len,
		      sizeof(struct pldm_msg_hdr) + PLDM_BASE_GET_PLDM_TYPES_RESP_BYTES);

	assert_response_header(resp_msg, instance, PLDM_GET_PLDM_TYPES);

	rc = decode_pldm_base_get_pldm_types_resp(
		resp_msg, resp_pldm_len - sizeof(struct pldm_msg_hdr), &types_resp);
	zassert_equal(rc, 0);
	zassert_equal(types_resp.completion_code, PLDM_SUCCESS);
	zassert_true((types_resp.pldm_types[PLDM_BASE / 8].byte & BIT(PLDM_BASE % 8)) != 0U);
	/* Firmware update (type 5) only when it is built in and started */
	zassert_equal((types_resp.pldm_types[PLDM_FWUP / 8].byte & BIT(PLDM_FWUP % 8)) != 0U,
		      FWU_OFFERED);
}

/**
 * @brief Verify GetPLDMTypes rejects an invalid length.
 * @details Sends GetPLDMTypes with a one-byte payload and checks it returns INVALID_LENGTH.
 * @ingroup tests_pldm_base
 */
ZTEST(pldm_base, test_get_types_rejects_invalid_length)
{
	PLDM_MSG_BUFFER(req_buf, PLDM_GET_TYPES_REQ_BYTES);
	PLDM_MSG_BUFFER(resp_buf, RESP_BUF_PAYLOAD_MAX);
	struct pldm_msg *req_msg = (struct pldm_msg *)req_buf;
	struct pldm_msg *resp_msg = (struct pldm_msg *)resp_buf;
	const uint8_t instance = 12U;
	struct pldm_header_info req_hdr = base_req_hdr(instance, PLDM_GET_PLDM_TYPES);
	uint8_t tid = 0x2aU;
	size_t resp_pldm_len;
	int rc;

	rc = encode_get_types_req(instance, req_msg);
	zassert_equal(rc, PLDM_SUCCESS);

	rc = pldm_base_build_response(&tid, NULL, &req_hdr, req_msg, 1U, resp_msg, &resp_pldm_len);
	zassert_equal(rc, 0);
	zassert_equal(resp_pldm_len, sizeof(struct pldm_msg_hdr) + 1U);

	assert_response_header(resp_msg, instance, PLDM_GET_PLDM_TYPES);
	zassert_equal(resp_msg->payload[0], PLDM_ERROR_INVALID_LENGTH);
}

/**
 * @brief Verify an unsupported base command returns an error.
 * @details Builds a response for undefined base command 0xFF and checks it returns
 * UNSUPPORTED_PLDM_CMD.
 * @ingroup tests_pldm_base
 */
ZTEST(pldm_base, test_unsupported_command_returns_error)
{
	PLDM_MSG_BUFFER(req_buf, 0U);
	PLDM_MSG_BUFFER(resp_buf, RESP_BUF_PAYLOAD_MAX);
	struct pldm_msg *req_msg = (struct pldm_msg *)req_buf;
	struct pldm_msg *resp_msg = (struct pldm_msg *)resp_buf;
	const uint8_t instance = 13U;
	const uint8_t unsupported_cmd = 0xffU;
	struct pldm_header_info req_hdr = base_req_hdr(instance, unsupported_cmd);
	uint8_t tid = 0x2aU;
	size_t resp_pldm_len;
	int rc;

	rc = encode_pldm_header_only(PLDM_REQUEST, instance, PLDM_BASE, unsupported_cmd, req_msg);
	zassert_equal(rc, PLDM_SUCCESS);

	rc = pldm_base_build_response(&tid, NULL, &req_hdr, req_msg, 0U, resp_msg, &resp_pldm_len);
	zassert_equal(rc, 0);
	zassert_equal(resp_pldm_len, sizeof(struct pldm_msg_hdr) + 1U);

	assert_response_header(resp_msg, instance, unsupported_cmd);
	zassert_equal(resp_msg->payload[0], PLDM_ERROR_UNSUPPORTED_PLDM_CMD);
}

/**
 * @brief Verify GetPLDMVersion rejects the next-part flag.
 * @details Sends GetPLDMVersion with the NEXTPART operation flag and checks it returns the invalid
 * transfer operation flag error.
 * @ingroup tests_pldm_base
 */
ZTEST(pldm_base, test_get_version_rejects_nextpart_flag)
{
	PLDM_MSG_BUFFER(req_buf, PLDM_GET_VERSION_REQ_BYTES);
	PLDM_MSG_BUFFER(resp_buf, RESP_BUF_PAYLOAD_MAX);
	struct pldm_msg *req_msg = (struct pldm_msg *)req_buf;
	struct pldm_msg *resp_msg = (struct pldm_msg *)resp_buf;
	const uint8_t instance = 11U;
	struct pldm_header_info req_hdr = base_req_hdr(instance, PLDM_GET_PLDM_VERSION);
	uint8_t tid = 0x2aU;
	size_t resp_pldm_len;
	int rc;

	rc = encode_get_version_req(instance, 0U, PLDM_GET_NEXTPART, PLDM_BASE, req_msg);
	zassert_equal(rc, PLDM_SUCCESS);

	rc = pldm_base_build_response(&tid, NULL, &req_hdr, req_msg, PLDM_GET_VERSION_REQ_BYTES,
				      resp_msg, &resp_pldm_len);
	zassert_equal(rc, 0);
	zassert_equal(resp_pldm_len, sizeof(struct pldm_msg_hdr) + 1U);

	assert_response_header(resp_msg, instance, PLDM_GET_PLDM_VERSION);
	zassert_equal(resp_msg->payload[0], PLDM_GET_PLDM_VERSION_INVALID_TRANSFER_OPERATION_FLAG);
}

/**
 * @brief Verify GetPLDMVersion returns the base version on success.
 * @details Builds a GetPLDMVersion response for the base type and checks a 14-byte payload,
 * success, transfer handle 0 and START_AND_END.
 * @ingroup tests_pldm_base
 */
ZTEST(pldm_base, test_get_version_base_success)
{
	PLDM_MSG_BUFFER(req_buf, PLDM_GET_VERSION_REQ_BYTES);
	PLDM_MSG_BUFFER(resp_buf, RESP_BUF_PAYLOAD_MAX);
	struct pldm_msg *req_msg = (struct pldm_msg *)req_buf;
	struct pldm_msg *resp_msg = (struct pldm_msg *)resp_buf;
	const uint8_t instance = 12U;
	struct pldm_header_info req_hdr = base_req_hdr(instance, PLDM_GET_PLDM_VERSION);
	uint8_t tid = 0x2aU;
	const struct pldm_get_version_resp *ver_resp;
	size_t payload_len;
	size_t resp_pldm_len;
	int rc;

	rc = encode_get_version_req(instance, 0U, PLDM_GET_FIRSTPART, PLDM_BASE, req_msg);
	zassert_equal(rc, PLDM_SUCCESS);

	rc = pldm_base_build_response(&tid, NULL, &req_hdr, req_msg, PLDM_GET_VERSION_REQ_BYTES,
				      resp_msg, &resp_pldm_len);
	zassert_equal(rc, 0);

	payload_len = resp_pldm_len - sizeof(struct pldm_msg_hdr);
	zassert_equal(payload_len, 14U);

	assert_response_header(resp_msg, instance, PLDM_GET_PLDM_VERSION);

	ver_resp = (const struct pldm_get_version_resp *)resp_msg->payload;
	zassert_equal(ver_resp->completion_code, PLDM_SUCCESS);
	zassert_equal(sys_le32_to_cpu(ver_resp->next_transfer_handle), 0U);
	zassert_equal(ver_resp->transfer_flag, PLDM_START_AND_END);
}

#if FWU_OFFERED
/**
 * @brief Verify GetPLDMVersion returns the firmware update version.
 * @details Builds a GetPLDMVersion response for the firmware update type and checks success and the
 * version data.
 * @ingroup tests_pldm_base
 */
ZTEST(pldm_base, test_get_version_fw_update)
{
	PLDM_MSG_BUFFER(req_buf, PLDM_GET_VERSION_REQ_BYTES);
	PLDM_MSG_BUFFER(resp_buf, RESP_BUF_PAYLOAD_MAX);
	struct pldm_msg *req_msg = (struct pldm_msg *)req_buf;
	struct pldm_msg *resp_msg = (struct pldm_msg *)resp_buf;
	const uint8_t instance = 15U;
	struct pldm_header_info req_hdr = base_req_hdr(instance, PLDM_GET_PLDM_VERSION);
	uint8_t tid = 0x2aU;
	const struct pldm_get_version_resp *ver_resp;
	size_t resp_pldm_len;
	int rc;

	rc = encode_get_version_req(instance, 0U, PLDM_GET_FIRSTPART, PLDM_FWUP, req_msg);
	zassert_equal(rc, PLDM_SUCCESS);

	rc = pldm_base_build_response(&tid, NULL, &req_hdr, req_msg, PLDM_GET_VERSION_REQ_BYTES,
				      resp_msg, &resp_pldm_len);
	zassert_equal(rc, 0);
	assert_response_header(resp_msg, instance, PLDM_GET_PLDM_VERSION);

	ver_resp = (const struct pldm_get_version_resp *)resp_msg->payload;
	zassert_equal(ver_resp->completion_code, PLDM_SUCCESS);
	zassert_equal(resp_pldm_len - sizeof(struct pldm_msg_hdr),
		      offsetof(struct pldm_get_version_resp, version_data) +
			      sizeof(tt_pldm_fw_update_versions));
	zassert_mem_equal(ver_resp->version_data, tt_pldm_fw_update_versions,
			  sizeof(tt_pldm_fw_update_versions));
}

/**
 * @brief Verify GetPLDMCommands returns the firmware update commands.
 * @details Builds a GetPLDMCommands response for the firmware update type and checks success, the
 * command bitmap and that RequestUpdate is in it.
 * @ingroup tests_pldm_base
 */
ZTEST(pldm_base, test_get_commands_fw_update)
{
	PLDM_MSG_BUFFER(req_buf, PLDM_GET_COMMANDS_REQ_BYTES);
	PLDM_MSG_BUFFER(resp_buf, RESP_BUF_PAYLOAD_MAX);
	struct pldm_msg *req_msg = (struct pldm_msg *)req_buf;
	struct pldm_msg *resp_msg = (struct pldm_msg *)resp_buf;
	const uint8_t instance = 16U;
	const ver32_t version = {0};
	struct pldm_header_info req_hdr = base_req_hdr(instance, PLDM_GET_PLDM_COMMANDS);
	bitfield8_t commands[PLDM_MAX_CMDS_PER_TYPE / 8] = {0};
	uint8_t tid = 0x2aU;
	uint8_t cc;
	size_t resp_pldm_len;
	int rc;

	rc = encode_get_commands_req(instance, PLDM_FWUP, version, req_msg);
	zassert_equal(rc, PLDM_SUCCESS);

	rc = pldm_base_build_response(&tid, NULL, &req_hdr, req_msg, PLDM_GET_COMMANDS_REQ_BYTES,
				      resp_msg, &resp_pldm_len);
	zassert_equal(rc, 0);
	assert_response_header(resp_msg, instance, PLDM_GET_PLDM_COMMANDS);

	rc = decode_get_commands_resp(resp_msg, resp_pldm_len - sizeof(struct pldm_msg_hdr), &cc,
				      commands);
	zassert_equal(rc, PLDM_SUCCESS);
	zassert_equal(cc, PLDM_SUCCESS);
	zassert_mem_equal(commands, tt_pldm_fw_update_commands, sizeof(commands));
	zassert_true((commands[PLDM_REQUEST_UPDATE / 8].byte & BIT(PLDM_REQUEST_UPDATE % 8)) != 0U);
}
#endif /* FWU_OFFERED */

#if defined(CONFIG_TT_PMCI_PLDM_FW_UPDATE) && defined(FWU_INIT_FAILS)
/**
 * @brief Verify the firmware update type is refused when its device did not start.
 * @details Builds GetPLDMVersion and GetPLDMCommands responses for the firmware update type, which
 * is built in but not started, and checks both report an invalid type.
 * @ingroup tests_pldm_base
 */
ZTEST(pldm_base, test_fw_update_not_started_refused)
{
	PLDM_MSG_BUFFER(req_buf, PLDM_GET_COMMANDS_REQ_BYTES);
	PLDM_MSG_BUFFER(resp_buf, RESP_BUF_PAYLOAD_MAX);
	struct pldm_msg *req_msg = (struct pldm_msg *)req_buf;
	struct pldm_msg *resp_msg = (struct pldm_msg *)resp_buf;
	const ver32_t version = {0};
	struct pldm_header_info req_hdr;
	uint8_t tid = 0x2aU;
	size_t resp_pldm_len;
	int rc;

	zassert_false(tt_pldm_fw_update_ready());

	req_hdr = base_req_hdr(17U, PLDM_GET_PLDM_VERSION);
	zassert_equal(encode_get_version_req(17U, 0U, PLDM_GET_FIRSTPART, PLDM_FWUP, req_msg),
		      PLDM_SUCCESS);
	rc = pldm_base_build_response(&tid, NULL, &req_hdr, req_msg, PLDM_GET_VERSION_REQ_BYTES,
				      resp_msg, &resp_pldm_len);
	zassert_equal(rc, 0);
	zassert_equal(resp_msg->payload[0],
		      PLDM_GET_PLDM_VERSION_INVALID_PLDM_TYPE_IN_REQUEST_DATA);

	req_hdr = base_req_hdr(18U, PLDM_GET_PLDM_COMMANDS);
	zassert_equal(encode_get_commands_req(18U, PLDM_FWUP, version, req_msg), PLDM_SUCCESS);
	rc = pldm_base_build_response(&tid, NULL, &req_hdr, req_msg, PLDM_GET_COMMANDS_REQ_BYTES,
				      resp_msg, &resp_pldm_len);
	zassert_equal(rc, 0);
	zassert_equal(resp_msg->payload[0],
		      PLDM_GET_PLDM_COMMANDS_INVALID_PLDM_TYPE_IN_REQUEST_DATA);
}
#endif

static void *pldm_base_setup(void)
{
#ifdef CONFIG_TT_PMCI_PLDM_FW_UPDATE
	/* The responder starts the firmware device at init; this test calls pldm_base directly */
	int rc = tt_pldm_fw_update_init();

	zassert_equal(rc == 0, FWU_OFFERED, "tt_pldm_fw_update_init() returned %d", rc);
#endif
	return NULL;
}

ZTEST_SUITE(pldm_base, NULL, pldm_base_setup, NULL, NULL, NULL);
