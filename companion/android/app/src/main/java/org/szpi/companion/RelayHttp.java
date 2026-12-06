package org.szpi.companion;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.InetAddress;
import java.net.Proxy;
import java.net.URI;
import java.util.Set;
import java.util.concurrent.TimeUnit;
import okhttp3.Authenticator;
import okhttp3.Call;
import okhttp3.ConnectionPool;
import okhttp3.CookieJar;
import okhttp3.OkHttpClient;
import okhttp3.Request;
import okhttp3.Response;
import okhttp3.ResponseBody;

final class RelayHttp {
    static OkHttpClient client() {
        return new OkHttpClient.Builder()
                .proxy(Proxy.NO_PROXY)
                .dns(host -> HostPolicy.publicAnswers(InetAddress.getAllByName(host + ".")))
                .connectionPool(new ConnectionPool(0, 1, TimeUnit.SECONDS))
                .cookieJar(CookieJar.NO_COOKIES)
                .authenticator(Authenticator.NONE).proxyAuthenticator(Authenticator.NONE)
                .followRedirects(false).followSslRedirects(false).retryOnConnectionFailure(false)
                .callTimeout(8, TimeUnit.SECONDS).connectTimeout(4, TimeUnit.SECONDS)
                .readTimeout(5, TimeUnit.SECONDS).build();
    }

    static Call get(OkHttpClient client, String raw, Set<String> allowed) {
        URI uri = HostPolicy.target(raw, allowed);
        Request request = new Request.Builder().url(uri.toASCIIString()).get().build();
        if (!request.url().host().equalsIgnoreCase(uri.getHost())) throw new IllegalArgumentException("域名无效");
        return client.newCall(request);
    }

    static byte[] body(Response response) throws IOException {
        ResponseBody body = response.body();
        if (body == null) return new byte[0];
        if (body.contentLength() > Wire.BODY_LIMIT) throw new IOException("响应超过 2048 字节");
        try (InputStream in = body.byteStream()) {
            ByteArrayOutputStream output = new ByteArrayOutputStream();
            byte[] buffer = new byte[512];
            int n;
            while ((n = in.read(buffer, 0, Math.min(buffer.length, Wire.BODY_LIMIT + 1 - output.size()))) != -1) {
                if (output.size() + n > Wire.BODY_LIMIT) throw new IOException("响应超过 2048 字节");
                output.write(buffer, 0, n);
            }
            return output.toByteArray();
        }
    }
}
