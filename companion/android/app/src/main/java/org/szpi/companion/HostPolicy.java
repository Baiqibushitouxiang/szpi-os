package org.szpi.companion;

import java.net.InetAddress;
import java.net.URI;
import java.net.UnknownHostException;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.regex.Pattern;

final class HostPolicy {
    private static final Pattern NAME = Pattern.compile(
        "(?=.{1,253}$)(?:[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?\\.)+[a-z](?:[a-z0-9-]{0,61}[a-z0-9])?");
    static String name(String input) {
        String host = input.toLowerCase(Locale.ROOT);
        if (!NAME.matcher(host).matches()) throw new IllegalArgumentException("请输入完整的公网域名");
        for (String suffix : new String[]{"local", "localhost", "internal", "localdomain", "lan", "home.arpa", "onion", "test", "invalid"}) {
            if (host.equals(suffix) || host.endsWith("." + suffix)) throw new IllegalArgumentException("禁止本地域名");
        }
        return host;
    }

    static URI target(String raw, Set<String> allowed) {
        URI uri = URI.create(raw);
        if (!"https".equalsIgnoreCase(uri.getScheme()) || uri.getHost() == null || uri.getRawUserInfo() != null
                || uri.getRawFragment() != null || !(uri.getPort() == -1 || uri.getPort() == 443))
            throw new IllegalArgumentException("仅接受 HTTPS 公网域名和默认端口");
        String host = name(uri.getHost());
        if (!allowed.contains(host)) throw new IllegalArgumentException("域名未经授权");
        return uri;
    }

    static List<InetAddress> publicAnswers(InetAddress[] answers) throws UnknownHostException {
        if (answers.length == 0) throw new UnknownHostException("域名无地址");
        for (InetAddress address : answers) {
            byte[] ip = address.getAddress();
            int a = ip[0] & 255, b = ip[1] & 255, c = ip[2] & 255;
            boolean reserved;
            if (ip.length == 4) {
                reserved = a == 0 || a == 10 || a == 127 || a >= 224
                        || a == 100 && (b & 192) == 64 || a == 169 && b == 254
                        || a == 172 && (b & 240) == 16 || a == 192 && (b == 168
                            || b == 0 && (c == 0 || c == 2) || b == 88 && c == 99)
                        || a == 198 && (b == 18 || b == 19 || b == 51 && c == 100)
                        || a == 203 && b == 0 && c == 113;
            } else {
                // 只连接全球单播，另排除协议分配、文档及隧道前缀。
                reserved = (a & 224) != 32 || a == 32 && (b == 2
                        || b == 1 && (c < 2 || c == 0x0d && (ip[3] & 255) == 0xb8))
                        || a == 0x3f && b == 0xff && (c & 0xf0) == 0;
            }
            if (reserved) throw new UnknownHostException("域名包含非公网地址");
        }
        return Arrays.asList(answers);
    }
}
