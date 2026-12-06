package org.szpi.companion;

import static org.junit.Assert.*;
import java.io.ByteArrayOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.List;
import org.junit.Test;

public final class WireTest {
    private byte[] frame(int type, int token, int seq, byte... data) {
        byte[] bytes = new byte[3 + data.length];
        bytes[0] = (byte) type;
        bytes[1] = (byte) token;
        bytes[2] = (byte) seq;
        System.arraycopy(data, 0, bytes, 3, data.length);
        return bytes;
    }
    @Test public void handshakeAndFailUseExactlyThreeBytes() {
        assertArrayEquals(frame(0xa1, 255, 0), Wire.control(Wire.HELLO, 255));
        assertTrue(Wire.isControl(frame(0xa2, 255, 0), Wire.ACK, 255));
        assertFalse(Wire.isControl(frame(0xa2, 254, 0), Wire.ACK, 255));
        assertFalse(Wire.isControl(frame(0xa2, 255, 1), Wire.ACK, 255));
        assertFalse(Wire.isControl(frame(0xa2, 255, 0, (byte)1), Wire.ACK, 255));
        assertArrayEquals(frame(0xa9, 128, 0), Wire.control(Wire.FAIL, 128));
    }
    @Test public void parsesUtf8AcrossFragmentsAndExactLength() {
        String text = "https://example.org/天气";
        byte[] url = text.getBytes(StandardCharsets.UTF_8);
        Wire.Get get = new Wire.Get(frame(0xa3, 205, 0, (byte)0, (byte)url.length));
        for (int i = 0; i < url.length; i++) assertNull(get.accept(frame(0xa4, 205, i + 1, url[i])));
        assertEquals(text, get.accept(frame(0xa5, 205, url.length + 1)));
        assertThrows(IllegalArgumentException.class, () -> get.accept(frame(0xa5, 205, url.length + 1)));
    }
    @Test public void enforcesBeginAndDataRules() {
        for (byte[] invalid : new byte[][]{frame(0xa3, 9, 1, (byte)0, (byte)1), frame(0xa3, 9, 0),
                frame(0xa3, 9, 0, (byte)1, (byte)0), frame(0xa3, 9, 0, (byte)0, (byte)0),
                frame(0xa3, 9, 0, (byte)0, (byte)241)}) {
            assertThrows(IllegalArgumentException.class, () -> new Wire.Get(invalid));
        }
        Wire.Get get = new Wire.Get(frame(0xa3, 9, 0, (byte)0, (byte)2));
        for (byte[] invalid : new byte[][]{frame(0xa4, 8, 1, (byte)1), frame(0xa4, 9, 2, (byte)1),
                frame(0xa4, 9, 1, new byte[18]), frame(0xa4, 9, 1), frame(0xa5, 9, 1), frame(0xa4, 9, 1, new byte[3])}) {
            assertThrows(IllegalArgumentException.class, () -> get.accept(invalid));
        }
        get.accept(frame(0xa4, 9, 1, (byte)0xc0, (byte)0xaf));
        assertThrows(IllegalArgumentException.class, () -> get.accept(frame(0xa5, 9, 2)));
    }
    @Test public void binaryResponseRoundTripsBoundariesAndBigEndianStatus() {
        for (int size : new int[]{0, 1, 17, 18, 2048}) {
            byte[] input = new byte[size];
            for (int i = 0; i < size; i++) input[i] = (byte)i;
            List<byte[]> packets = Wire.response(254, 503, input);
            assertArrayEquals(frame(0xa6, 254, 0, (byte)1, (byte)247), packets.get(0));
            ByteArrayOutputStream bytes = new ByteArrayOutputStream();
            for (int i = 1; i < packets.size() - 1; i++) {
                byte[] packet = packets.get(i);
                assertTrue(packet.length > 3 && packet.length <= 20);
                assertArrayEquals(frame(0xa7, 254, i), Arrays.copyOf(packet, 3));
                bytes.write(packet, 3, packet.length - 3);
            }
            assertArrayEquals(input, bytes.toByteArray());
            assertArrayEquals(frame(0xa8, 254, packets.size() - 1), packets.get(packets.size() - 1));
        }
        assertThrows(IllegalArgumentException.class, () -> Wire.response(1, 200, new byte[2049]));
    }
}
