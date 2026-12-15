package com.linas.api

import org.junit.Assert.assertEquals
import org.junit.Test
import java.io.ByteArrayInputStream
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate

class CertTrustTest {
    @Test
    fun hostOfBindsHostAndPort() {
        assertEquals("192.168.1.10:8443", CertTrust.hostOf("https://192.168.1.10:8443"))
        assertEquals("nas.example.com:443", CertTrust.hostOf("https://nas.example.com"))
        assertEquals("nas.example.com:80", CertTrust.hostOf("http://nas.example.com"))
        assertEquals("", CertTrust.hostOf(""))
        assertEquals("", CertTrust.hostOf("not a url"))
    }

    @Test
    fun fingerprintMatchesOpenSslSha256() {
        val cert = CertificateFactory.getInstance("X.509")
            .generateCertificate(ByteArrayInputStream(TEST_CERT.toByteArray())) as X509Certificate
        // 与 `openssl x509 -noout -fingerprint -sha256` 的输出一致
        assertEquals(
            "0A:17:8F:1A:66:E5:9B:59:EF:09:79:DE:20:9B:CA:7B:" +
                "31:6D:FA:1E:FE:EB:30:6A:D0:13:E1:4B:7B:C0:66:AE",
            CertTrust.fingerprint(cert),
        )
    }

    private companion object {
        val TEST_CERT = """
-----BEGIN CERTIFICATE-----
MIIDDTCCAfWgAwIBAgIUC7NK5sZqNZoCKzyUVTU0MEY+FeAwDQYJKoZIhvcNAQEL
BQAwFTETMBEGA1UEAwwKbGluYXMtdGVzdDAgFw0yNjEyMTUwMzI2MzVaGA8yMTI2
MTEyMTAzMjYzNVowFTETMBEGA1UEAwwKbGluYXMtdGVzdDCCASIwDQYJKoZIhvcN
AQEBBQADggEPADCCAQoCggEBANZ9am/vtm5d+PwRFh2ve3J3AO0kXcWR1POzCsJe
2f4ig6NzqHksq1Q7Tppy/Z9duUjtjj5z08r/c7JoJdrt8jUcoogfdj8P7YQQHCzm
oNP4IkrR146WZrXrTQAQO5JnCfKEx3aIckAp32OILXhWBt32m/fvaxTcGIuODIxA
rY6vTp2CRjDqxtsDF70HAq37KbUXDMULLOVP29FGIkK+U9tpy3a9ZsGXz6TW6KMr
u6VZ30ULgxpMigjK+IM8ch6AsZoP8otTR5WLmjkJJYSX1oLhweZVh22uge+1ykxz
H2hmK1ciq6sHW+JFB9jAcG9oArEl7ZKomgLYiIYZ2dXNNY8CAwEAAaNTMFEwHQYD
VR0OBBYEFHpShO0PZG5J+kXM7PuMk1UMNvCfMB8GA1UdIwQYMBaAFHpShO0PZG5J
+kXM7PuMk1UMNvCfMA8GA1UdEwEB/wQFMAMBAf8wDQYJKoZIhvcNAQELBQADggEB
ABYgergtnK/Fk/okUf9ckC7r0hY6+wQRhMncbzCCWWgyhbs2n/fZrHEtnY3Vqv0C
PKtC5gMNFM6xsW7Ydy5UPNERAfw2igPf/WZAVT7EtiXDdIOeW3HTA+NsZRD9nkGz
zNSz2w4crBO1O7BFtVAVGdusPT7JxqRBRML/+Q6/zXd3JI2NJI7wKUoOXcB91ggJ
z3Q79QEx2P747smi1uCEQU7grTKKlNgHymVYs34CM+oOQPnuq8hjCGmpc86p7/EG
aAAZ0+AQcGStUrugeXe6GRlrKM9kT0Qm/Xes3Afg+xX5nOMXQ0p4/nwXqADOfu0u
qYc+l4GgaSRUGczphbXabe4=
-----END CERTIFICATE-----
""".trimIndent()
    }
}
