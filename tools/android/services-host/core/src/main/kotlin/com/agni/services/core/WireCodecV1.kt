package com.agni.services.core

import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Little-endian versioned wire v1 codec matching schema/wire-v1.json and android-services/src/lib.agni.
 * Header layout (32 bytes):
 *   magic[4] = "AGSV"
 *   schema[4] = 1
 *   op[2], service_id[2], error_code[2], flags[2]
 *   session_gen[4], request_id[8], payload_len[4]
 */
data class WireFrameHeader(
    val schemaVersion: Int = WireCodecV1.SCHEMA_VERSION,
    val op: WireOp,
    val serviceId: ServiceId,
    val error: ServiceError = ServiceError.OK,
    val flags: Int = 0,
    val sessionGeneration: Int,
    val requestId: Long,
    val payloadLen: Int,
)

data class WireFrame(
    val header: WireFrameHeader,
    val payload: ByteArray,
) {
    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is WireFrame) return false
        return header == other.header && payload.contentEquals(other.payload)
    }

    override fun hashCode(): Int = 31 * header.hashCode() + payload.contentHashCode()
}

object WireCodecV1 {
    const val SCHEMA_VERSION = 1
    const val HEADER_BYTES = 32
    const val MAX_PAYLOAD_BYTES = 16 * 1024 * 1024
    private val MAGIC = byteArrayOf(0x41, 0x47, 0x53, 0x56) // "AGSV"

    fun encode(header: WireFrameHeader, payload: ByteArray): ServiceResult<ByteArray> {
        if (header.schemaVersion != SCHEMA_VERSION) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.UNSUPPORTED_API, header.schemaVersion))
        }
        if (payload.size > MAX_PAYLOAD_BYTES || header.payloadLen != payload.size) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, payload.size))
        }
        val buf = ByteBuffer.allocate(HEADER_BYTES + payload.size).order(ByteOrder.LITTLE_ENDIAN)
        buf.put(MAGIC)
        buf.putInt(header.schemaVersion)
        buf.putShort(header.op.code.toShort())
        buf.putShort(header.serviceId.code.toShort())
        buf.putShort(header.error.code.toShort())
        buf.putShort(header.flags.toShort())
        buf.putInt(header.sessionGeneration)
        buf.putLong(header.requestId)
        buf.putInt(header.payloadLen)
        buf.put(payload)
        return ServiceResult.Success(buf.array())
    }

    fun decode(bytes: ByteArray): ServiceResult<WireFrame> {
        if (bytes.size < HEADER_BYTES) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, bytes.size, "truncated"))
        }
        for (i in 0 until 4) {
            if (bytes[i] != MAGIC[i]) {
                return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, i, "bad_magic"))
            }
        }
        val buf = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN)
        buf.position(4)
        val schema = buf.getInt()
        if (schema != SCHEMA_VERSION) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.UNSUPPORTED_API, schema, "schema_mismatch"))
        }
        val opCode = buf.getShort().toInt() and 0xFFFF
        val svcCode = buf.getShort().toInt() and 0xFFFF
        val errCode = buf.getShort().toInt() and 0xFFFF
        val flags = buf.getShort().toInt() and 0xFFFF
        val sessionGen = buf.getInt()
        val reqId = buf.getLong()
        val payloadLen = buf.getInt()
        if (payloadLen < 0 || payloadLen > MAX_PAYLOAD_BYTES) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED, payloadLen))
        }
        if (bytes.size < HEADER_BYTES + payloadLen) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, payloadLen, "short_payload"))
        }
        val op = WireOp.fromCode(opCode)
            ?: return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, opCode, "bad_op"))
        val svc = ServiceId.fromCode(svcCode)
            ?: return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, svcCode, "bad_service"))
        if (ServiceError.entries.none { it.code == errCode }) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, errCode, "bad_error"))
        }
        val payload = bytes.copyOfRange(HEADER_BYTES, HEADER_BYTES + payloadLen)
        return ServiceResult.Success(
            WireFrame(
                WireFrameHeader(
                    schemaVersion = schema,
                    op = op,
                    serviceId = svc,
                    error = ServiceError.fromCode(errCode),
                    flags = flags,
                    sessionGeneration = sessionGen,
                    requestId = reqId,
                    payloadLen = payloadLen,
                ),
                payload,
            ),
        )
    }
}
