package org.szpi.companion;

import static org.junit.Assert.*;
import java.io.IOException;
import java.net.InetAddress;
import java.net.UnknownHostException;
import java.util.Collections;
import java.util.Set;
import java.util.concurrent.TimeUnit;
import okhttp3.*;
import okhttp3.mockwebserver.*;
import okhttp3.tls.HandshakeCertificates;
import okhttp3.tls.HeldCertificate;
import org.junit.Test;

public final class RelayHttpTest {
    private final Set<String> allowed = Collections.singleton("example.org");
    @Test public void exactHttpsOriginConsent() {
        assertEquals("example.org", HostPolicy.name("Example.Org"));
        assertEquals("/路径", HostPolicy.target("https://example.org/路径", allowed).getPath());
        for (String url : new String[]{"http://example.org/x","https://example.org:8080/","https://u:p@example.org",
                "https://127.1", "https://[::1]", "https://example.org.local", "https://example.org.other.com",
                "https://other.example.org", "https://example.org./", "https://example.org/%20#frag",
                "https://example.org\\@other.org", "https://example.org%2f@other.org", "file:///etc/hosts"})
            assertThrows(url, IllegalArgumentException.class, () -> HostPolicy.target(url, allowed));
        for (String name : new String[]{"127.0.0.1","2130706433","0x7f000001","localhost","a.local","a.internal",
                "a.home.arpa","*.example.org","foo.lan","1.2.3.4","a.example.org:443"})
            assertThrows(name, IllegalArgumentException.class, () -> HostPolicy.name(name));
    }
    @Test public void dnsRejectsEvenOneNonPublicAnswer() throws Exception {
        InetAddress publicIp = InetAddress.getByName("8.8.8.8");
        for (String ip : new String[]{"0.0.0.0","10.0.0.1","127.0.0.1","100.64.0.1","169.254.169.254",
                "172.31.255.255","192.168.1.1","198.19.1.1","224.1.1.1","255.255.255.255","::1","fc00::1",
                "fe80::1","ff02::1","2001:db8::1","2002:7f00:1::","::ffff:127.0.0.1","64:ff9b::7f00:1"}) {
            InetAddress bad = InetAddress.getByName(ip);
            assertThrows(ip, UnknownHostException.class, () -> HostPolicy.publicAnswers(new InetAddress[]{publicIp, bad}));
        }
        assertEquals(2, HostPolicy.publicAnswers(new InetAddress[]{publicIp, InetAddress.getByName("2606:4700:4700::1111")}).size());
    }
    @Test public void tlsGetDoesNotFollowRedirectOrForwardCredentials() throws Exception {
        HeldCertificate cert = new HeldCertificate.Builder().addSubjectAlternativeName("example.org").build();
        HandshakeCertificates serverTls = new HandshakeCertificates.Builder().heldCertificate(cert).build();
        HandshakeCertificates testTrust = new HandshakeCertificates.Builder().addTrustedCertificate(cert.certificate()).build();
        try (MockWebServer server = new MockWebServer()) {
            server.setProtocols(Collections.singletonList(Protocol.HTTP_1_1));
            server.useHttps(serverTls.sslSocketFactory(), false);
            server.start(InetAddress.getLoopbackAddress(), 0);
            OkHttpClient client = RelayHttp.client().newBuilder()
                    // 仅测试把已授权域名映射到主机内的 TLS 测试服务。
                    .addInterceptor(chain -> chain.proceed(chain.request().newBuilder()
                            .url(chain.request().url().newBuilder().port(server.getPort()).build()).build()))
                    .dns(host -> Collections.singletonList(InetAddress.getLoopbackAddress()))
                    .sslSocketFactory(testTrust.sslSocketFactory(), testTrust.trustManager()).build();
            server.enqueue(new MockResponse().setResponseCode(302).addHeader("Location", server.url("/secret"))
                    .addHeader("Set-Cookie", "secret=value"));
            server.enqueue(new MockResponse().setChunkedBody("a".repeat(2048), 181));
            server.enqueue(new MockResponse().setChunkedBody("b".repeat(2049), 300));
            try (Response redir = RelayHttp.get(client, "https://example.org/start", allowed).execute()) {
                assertEquals(302, redir.code());
            }
            try (Response ok = RelayHttp.get(client, "https://example.org/public", allowed).execute()) {
                assertEquals(2048, RelayHttp.body(ok).length);
            }
            try (Response tooBig = RelayHttp.get(client, "https://example.org/large", allowed).execute()) {
                assertThrows(IOException.class, () -> RelayHttp.body(tooBig));
            }
            assertEquals(3, server.getRequestCount());
            for (String path : new String[]{"/start","/public","/large"}) {
                RecordedRequest request = server.takeRequest(2, TimeUnit.SECONDS);
                assertNotNull(request);
                assertEquals("GET", request.getMethod());
                assertEquals(path, request.getPath());
                assertNull(request.getHeader("Cookie"));
                assertNull(request.getHeader("Authorization"));
                assertNull(request.getHeader("Proxy-Authorization"));
            }
        }
    }
}
