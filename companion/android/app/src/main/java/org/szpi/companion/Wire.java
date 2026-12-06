package org.szpi.companion;

import java.nio.ByteBuffer;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

final class Wire {
    static final int HELLO = 0xa1, ACK = 0xa2, GET_BEGIN = 0xa3, GET_DATA = 0xa4, GET_END = 0xa5;
    static final int RESP_BEGIN = 0xa6, RESP_DATA = 0xa7, RESP_END = 0xa8, FAIL = 0xa9;
    static final int PACKET = 20, HEADER = 3, URL_LIMIT = 240, BODY_LIMIT = 2048;

    static int u(byte value) { return value & 255; }

    static byte[] control(int type, int token) {
        return new byte[]{(byte) type, (byte) token, 0};
    }

    static boolean isControl(byte[] packet, int type, int token) {
        return packet.length == HEADER && u(packet[0]) == type && u(packet[1]) == token && packet[2] == 0;
    }

    static final class Get {
        final int token;
        private final byte[] bytes;
        private int used, seq = 1;
        private boolean ended;

        Get(byte[] begin) {
            if (begin.length != 5 || u(begin[0]) != GET_BEGIN || begin[2] != 0)
                throw new IllegalArgumentException("请求起始帧无效");
            int length = u(begin[3]) * 256 + u(begin[4]);
            if (length < 1 || length > URL_LIMIT) throw new IllegalArgumentException("URL 长度超限");
            token = u(begin[1]);
            bytes = new byte[length];
        }

        String accept(byte[] frame) {
            if (ended || frame.length < HEADER || frame.length > PACKET || u(frame[1]) != token || u(frame[2]) != seq)
                throw new IllegalArgumentException("请求帧顺序或长度无效");
            int size = frame.length - HEADER;
            if (u(frame[0]) == GET_DATA && size > 0 && used + size <= bytes.length) {
                System.arraycopy(frame, HEADER, bytes, used, size);
                used += size;
                seq++;
                return null;
            }
            if (u(frame[0]) != GET_END || size != 0 || used != bytes.length)
                throw new IllegalArgumentException("URL 分片不完整");
            ended = true;
            try {
                return StandardCharsets.UTF_8.newDecoder().decode(ByteBuffer.wrap(bytes)).toString();
            } catch (CharacterCodingException e) {
                throw new IllegalArgumentException("URL 编码无效", e);
            }
        }
    }

    static List<byte[]> response(int token, int status, byte[] body) {
        if (body.length > BODY_LIMIT || status < 100 || status > 599) throw new IllegalArgumentException("响应无效");
        List<byte[]> result = new ArrayList<>();
        result.add(new byte[]{(byte) RESP_BEGIN, (byte) token, 0, (byte)(status >>> 8), (byte)status});
        for (int offset = 0; offset < body.length; offset += PACKET - HEADER) {
            int n = Math.min(body.length - offset, PACKET - HEADER);
            byte[] frame = new byte[HEADER + n];
            frame[0] = (byte) RESP_DATA;
            frame[1] = (byte) token;
            frame[2] = (byte) result.size();
            System.arraycopy(body, offset, frame, HEADER, n);
            result.add(frame);
        }
        result.add(new byte[]{(byte) RESP_END, (byte) token, (byte) result.size()});
        return result;
    }
}
