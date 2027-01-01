#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <WebServer.h>
#include <Preferences.h>
#include <esp_wifi.h>
#include <lwip/ip6_addr.h>
#include <EspUsbDevice.h>
#include <esp_netif.h>
#include <lwip/dns.h>

// Network and service objects
Preferences prefs;
WebServer webServer(80);
WiFiUDP dnsServer;
WiFiUDP dnsUpstream;

// Default custom DNS list (supports both IPv4 and IPv6)
// Format:
//   "domain"          -> resolves A to ESP32 AP IP (192.168.4.1)
//   "domain ipv4"     -> resolves A to custom IPv4
//   "domain ipv6"     -> resolves AAAA to custom IPv6
const char* DEFAULT_CUSTOM_DNS =
R"(# Resolve to ESP32-S3 AP IP (192.168.4.1)
relay.local
esp32.local

# Nintendo connectivity-check hosts (handled by local HTTP server)
conntest.nintendowifi.net
ctest.cdn.nintendo.net
ctest.p01.ctest.srv.nintendo.net
ctest-dl-lp1.cdn.nintendo.net
ctest-ul-lp1.cdn.nintendo.net
api.p01.lp1.ctest.srv.nintendo.net
api-ipv6.p01.lp1.ctest.srv.nintendo.net

# Example: resolve to specific IPv4 and IPv6 addresses
# nas.local 192.168.1.100
# nas.local fd00::100
)";

// Default DNS allowlist (only matching domains are forwarded to upstream DNS)
const char* DEFAULT_ALLOWLIST =
R"(# Add allowed domains here (one per line, # for comments)

# Microsoft connection test
msftconnecttest.com

# Github
github.com
)";

// Default configuration
String staSsid = "";
String staPass = "";
String apSsid = "SwitchNetBridge";
String apPass = "password";
String upstreamDnsStr = ""; // Blank = auto-obtain from upstream AP DHCP
String customDnsRaw = DEFAULT_CUSTOM_DNS;
String allowlistRaw = DEFAULT_ALLOWLIST;
bool showAllowDns = false;
bool showBlockDns = false;

// TX power options for the radio, selectable from the web UI. Index maps to
// the wifi_power_t enum below (default = 18.5dBm, a good balance of range
// and heat on the small S3-Zero dongle).
static const wifi_power_t TX_POWER_LEVELS[] = {
    WIFI_POWER_15dBm, WIFI_POWER_18_5dBm, WIFI_POWER_19_5dBm
};
static const char* TX_POWER_LABELS[] = { "15", "18.5", "19.5" };
#define TX_POWER_DEFAULT_INDEX 1
int txPowerIndex = TX_POWER_DEFAULT_INDEX;

IPAddress apIP(192, 168, 4, 1);
IPAddress apGateway(192, 168, 4, 1);
IPAddress apSubnet(255, 255, 255, 0);
IPAddress apDhcpStart(192, 168, 4, 2);
IPAddress upstreamDnsIP(0, 0, 0, 0);

volatile bool apStarted = false;
volatile bool naptEnabled = false;
uint8_t dnsBuf[512];
uint8_t upstreamRespBuf[512];

// Controlled STA reconnect and NAPT retry timing
unsigned long lastStaRetryMs = 0;
const unsigned long STA_RETRY_INTERVAL_MS = 30000;
unsigned long lastNaptRetryMs = 0;
const unsigned long NAPT_RETRY_INTERVAL_MS = 1000;

// Upstream (internet source) selection
enum UpstreamMode : uint8_t {
    UPSTREAM_STA = 0,      // Wireless station (connect to a Wi-Fi AP)
    UPSTREAM_USB_NCM = 1   // USB CDC-NCM device (Windows/Android USB tethering)
};
int upstreamMode = UPSTREAM_STA;

// USB device: a CDC ACM console (always present) plus an optional CDC-NCM
// network function used when the upstream is USB NCM.
EspUsbDevice usbDevice;
EspUsbDeviceCdcSerial usbConsole(usbDevice, "Console");
EspUsbDeviceNet* usbNet = nullptr;
bool usbNcmStarted = false;
bool usbNcmLinkUp = false;

// With ARDUINO_USB_CDC_ON_BOOT=0 (required by EspUsbDevice) the core maps
// "Serial" to UART0. Redirect it to the EspUsbDevice CDC console so the debug
// logs go over USB instead.
#ifdef Serial
#undef Serial
#endif
#define Serial usbConsole

// Forward declarations for helpers defined later in this file
bool upstreamIsUp();
void updateUpstreamDnsNcm();
void initUsbDevice();
void startNcmNetwork();
void loopSta();
void loopUsbNcm();

// Load settings from NVS
void loadConfig() {
    if (prefs.begin("relay_cfg", true)) {
        staSsid = prefs.getString("sta_ssid", "");
        staPass = prefs.getString("sta_pass", "");
        apSsid = prefs.getString("ap_ssid", "SwitchNetBridge");
        apPass = prefs.getString("ap_pass", "password");
        upstreamDnsStr = prefs.getString("up_dns", "");
        upstreamDnsStr.trim();
        customDnsRaw = prefs.getString("custom_dns", DEFAULT_CUSTOM_DNS);
        allowlistRaw = prefs.getString("allowlist", DEFAULT_ALLOWLIST);
        showAllowDns = prefs.getBool("show_allow_dns", false);
        showBlockDns = prefs.getBool("show_block_dns", false);
        upstreamMode = prefs.getInt("upstream", UPSTREAM_STA);
        if (upstreamMode != UPSTREAM_STA && upstreamMode != UPSTREAM_USB_NCM) {
            upstreamMode = UPSTREAM_STA;
        }
        txPowerIndex = prefs.getInt("tx_power", TX_POWER_DEFAULT_INDEX);
        if (txPowerIndex < 0 || txPowerIndex > 2) {
            txPowerIndex = TX_POWER_DEFAULT_INDEX;
        }
        prefs.end();
    } else {
        Serial.println("[CFG] No saved config found, using defaults.");
    }

    if (upstreamDnsStr.length() > 0 && upstreamDnsIP.fromString(upstreamDnsStr)) {
        Serial.printf("[DNS] Manual Upstream DNS: %s\n", upstreamDnsIP.toString().c_str());
    } else {
        upstreamDnsIP = IPAddress(0, 0, 0, 0);
    }
}

// Save settings to NVS
void saveConfig() {
    prefs.begin("relay_cfg", false);
    prefs.putString("sta_ssid", staSsid);
    prefs.putString("sta_pass", staPass);
    prefs.putString("ap_ssid", apSsid);
    prefs.putString("ap_pass", apPass);
    prefs.putString("up_dns", upstreamDnsStr);
    prefs.putString("custom_dns", customDnsRaw);
    prefs.putString("allowlist", allowlistRaw);
    prefs.putBool("show_allow_dns", showAllowDns);
    prefs.putBool("show_block_dns", showBlockDns);
    prefs.putInt("upstream", upstreamMode);
    prefs.putInt("tx_power", txPowerIndex);
    prefs.end();
}

// Extract queried domain name, QTYPE, and end offset of the Question section
String parseDnsQuery(const uint8_t* buf, int len, uint16_t& qType, int& qEndOffset) {
    qType = 0;
    qEndOffset = 0;
    if (len < 17) return "";

    String domain = "";
    int pos = 12; // DNS header is 12 bytes
    while (pos < len && buf[pos] != 0) {
        uint8_t labelLen = buf[pos];
        if (labelLen > 63 || pos + labelLen >= len) return "";
        if (domain.length() > 0) domain += ".";
        for (int i = 1; i <= labelLen; i++) {
            domain += (char)tolower(buf[pos + i]);
        }
        pos += labelLen + 1;
    }

    if (pos + 4 >= len) return "";
    pos++; // Skip null terminator of QNAME
    qType = ((uint16_t)buf[pos] << 8) | buf[pos + 1];
    qEndOffset = pos + 4; // Skip QTYPE (2 bytes) and QCLASS (2 bytes)
    return domain;
}

// Search custom DNS list for IPv4 (qType=1) or IPv6 (qType=28) match
bool findCustomDnsRecord(const String& domain, uint16_t qType, uint8_t* outAddr, int& outAddrLen, bool& domainMatched) {
    outAddrLen = 0;
    domainMatched = false;
    if (domain.length() == 0 || customDnsRaw.length() == 0) return false;

    int start = 0;
    while (start < (int)customDnsRaw.length()) {
        int end = customDnsRaw.indexOf('\n', start);
        if (end == -1) end = customDnsRaw.length();

        String line = customDnsRaw.substring(start, end);
        line.trim();
        start = end + 1;

        if (line.length() == 0 || line.startsWith("#")) continue;

        int sep = line.indexOf(' ');
        if (sep == -1) sep = line.indexOf('\t');

        String ruleDomain;
        String ipStr;
        if (sep == -1) {
            ruleDomain = line;
            ipStr = "";
        } else {
            ruleDomain = line.substring(0, sep);
            ipStr = line.substring(sep + 1);
            ipStr.trim();
        }
        ruleDomain.toLowerCase();

        if (ruleDomain.length() > 0 && (domain == ruleDomain || domain.endsWith("." + ruleDomain))) {
            domainMatched = true;

            // No IP specified -> default to ESP32 AP IPv4
            if (ipStr.length() == 0) {
                if (qType == 1) {
                    for (int i = 0; i < 4; i++) outAddr[i] = apIP[i];
                    outAddrLen = 4;
                    return true;
                }
                continue;
            }

            // IPv6 address (contains ':')
            if (ipStr.indexOf(':') != -1) {
                if (qType == 28) {
                    ip6_addr_t ip6;
                    if (ip6addr_aton(ipStr.c_str(), &ip6)) {
                        memcpy(outAddr, ip6.addr, 16);
                        outAddrLen = 16;
                        return true;
                    }
                }
                continue;
            }

            // IPv4 address
            if (qType == 1) {
                IPAddress tmpIP;
                if (tmpIP.fromString(ipStr)) {
                    for (int i = 0; i < 4; i++) outAddr[i] = tmpIP[i];
                    outAddrLen = 4;
                    return true;
                }
            }
        }
    }
    return false;
}

// Check if domain matches any rule in the allowlist
bool isDomainAllowed(const String& domain) {
    if (domain.length() == 0 || allowlistRaw.length() == 0) return false;

    int start = 0;
    while (start < (int)allowlistRaw.length()) {
        int end = allowlistRaw.indexOf('\n', start);
        if (end == -1) end = allowlistRaw.length();

        String rule = allowlistRaw.substring(start, end);
        rule.trim();
        rule.toLowerCase();
        start = end + 1;

        if (rule.length() > 0 && !rule.startsWith("#")) {
            if (domain == rule || domain.indexOf(rule) >= 0) {
                return true;
            }
        }
    }

    return false;
}

// Send a synthetic DNS response for A (4 bytes), AAAA (16 bytes), or NODATA (0 bytes)
void sendCustomDnsResponse(IPAddress clientIP, uint16_t clientPort, uint16_t qType, int qEndOffset, const uint8_t* addr, int addrLen) {
    if (qEndOffset + 12 + addrLen > (int)sizeof(dnsBuf)) return;

    dnsBuf[2] = 0x81;  // QR=1, RD=1
    dnsBuf[3] = 0x80;  // RA=1, RCODE=0 (NOERROR)
    dnsBuf[8] = 0x00;  // NSCOUNT = 0
    dnsBuf[9] = 0x00;
    dnsBuf[10] = 0x00; // ARCOUNT = 0
    dnsBuf[11] = 0x00;

    int respLen = qEndOffset;

    if ((qType == 1 && addrLen == 4) || (qType == 28 && addrLen == 16)) {
        dnsBuf[6] = 0x00;
        dnsBuf[7] = 0x01; // ANCOUNT = 1

        // Answer section
        dnsBuf[respLen++] = 0xC0; // Name pointer to offset 12
        dnsBuf[respLen++] = 0x0C;
        dnsBuf[respLen++] = (qType >> 8) & 0xFF; // Type A (1) or AAAA (28)
        dnsBuf[respLen++] = qType & 0xFF;
        dnsBuf[respLen++] = 0x00; // Class IN
        dnsBuf[respLen++] = 0x01;
        dnsBuf[respLen++] = 0x00; // TTL: 60 seconds
        dnsBuf[respLen++] = 0x00;
        dnsBuf[respLen++] = 0x00;
        dnsBuf[respLen++] = 0x3C;
        dnsBuf[respLen++] = 0x00; // RDLENGTH: 4 or 16 bytes
        dnsBuf[respLen++] = (uint8_t)addrLen;
        memcpy(&dnsBuf[respLen], addr, addrLen);
        respLen += addrLen;
    } else {
        // Return NOERROR with 0 answers (NODATA)
        dnsBuf[6] = 0x00;
        dnsBuf[7] = 0x00; // ANCOUNT = 0
    }

    dnsServer.beginPacket(clientIP, clientPort);
    dnsServer.write(dnsBuf, respLen);
    dnsServer.endPacket();
}

// Send a clean NXDOMAIN response (strips EDNS0/additional sections)
void sendNxDomainResponse(IPAddress clientIP, uint16_t clientPort, int qEndOffset) {
    if (qEndOffset <= 0 || qEndOffset > (int)sizeof(dnsBuf)) return;

    dnsBuf[2] = 0x81;  // QR=1, RD=1
    dnsBuf[3] = 0x83;  // RA=1, RCODE=3 (NXDOMAIN)
    dnsBuf[6] = 0x00;  // ANCOUNT = 0
    dnsBuf[7] = 0x00;
    dnsBuf[8] = 0x00;  // NSCOUNT = 0
    dnsBuf[9] = 0x00;
    dnsBuf[10] = 0x00; // ARCOUNT = 0
    dnsBuf[11] = 0x00;

    dnsServer.beginPacket(clientIP, clientPort);
    dnsServer.write(dnsBuf, qEndOffset);
    dnsServer.endPacket();
}

// Skip a DNS name field (handles both standard labels and 0xC0 compression pointers)
int skipDnsName(const uint8_t* buf, int len, int pos) {
    while (pos < len) {
        uint8_t labelLen = buf[pos];
        if (labelLen == 0) {
            return pos + 1;
        }
        if ((labelLen & 0xC0) == 0xC0) {
            return (pos + 2 <= len) ? (pos + 2) : -1;
        }
        pos += labelLen + 1;
    }
    return -1;
}

// Parse upstream DNS response and print resolved IPv4/IPv6 addresses
void logUpstreamDnsResponse(const String& domain, uint16_t qType, const uint8_t* buf, int len) {
    if (len < 12) return;

    uint16_t qdCount = ((uint16_t)buf[4] << 8) | buf[5];
    uint16_t anCount = ((uint16_t)buf[6] << 8) | buf[7];
    int pos = 12;

    // Skip Question section
    for (uint16_t i = 0; i < qdCount; i++) {
        pos = skipDnsName(buf, len, pos);
        if (pos < 0 || pos + 4 > len) return;
        pos += 4; // QTYPE (2) + QCLASS (2)
    }

    // Parse Answer section
    String ipList = "";
    for (uint16_t i = 0; i < anCount; i++) {
        pos = skipDnsName(buf, len, pos);
        if (pos < 0 || pos + 10 > len) break;

        uint16_t rType = ((uint16_t)buf[pos] << 8) | buf[pos + 1];
        uint16_t rdLen = ((uint16_t)buf[pos + 8] << 8) | buf[pos + 9];
        pos += 10; // TYPE(2) + CLASS(2) + TTL(4) + RDLENGTH(2)

        if (pos + rdLen > len) break;

        if (rType == 1 && rdLen == 4) { // A (IPv4)
            IPAddress ip(buf[pos], buf[pos + 1], buf[pos + 2], buf[pos + 3]);
            if (ipList.length() > 0) ipList += ", ";
            ipList += ip.toString();
        } else if (rType == 28 && rdLen == 16) { // AAAA (IPv6)
            ip6_addr_t ip6;
            memcpy(ip6.addr, &buf[pos], 16);
            if (ipList.length() > 0) ipList += ", ";
            ipList += ip6addr_ntoa(&ip6);
        }
        pos += rdLen;
    }

    if (ipList.length() > 0) {
        Serial.printf("[DNS FWD] %s (Type %u) -> %s\n", domain.c_str(), qType, ipList.c_str());
    } else {
        Serial.printf("[DNS FWD] %s (Type %u) -> (no IP, ANCOUNT=%u)\n", domain.c_str(), qType, anCount);
    }
}

// Handle incoming DNS queries on UDP port 53
void handleDnsFilter() {
    int packetSize = dnsServer.parsePacket();
    if (packetSize <= 0 || packetSize > (int)sizeof(dnsBuf)) return;

    int len = dnsServer.read(dnsBuf, sizeof(dnsBuf));
    IPAddress clientIP = dnsServer.remoteIP();
    uint16_t clientPort = dnsServer.remotePort();

    uint16_t qType = 0;
    int qEndOffset = 0;
    String domain = parseDnsQuery(dnsBuf, len, qType, qEndOffset);
    if (domain.length() == 0) return;

    // 1. Check Custom DNS IP List (IPv4 & IPv6)
    uint8_t addrBuf[16];
    int addrLen = 0;
    bool domainMatched = false;
    findCustomDnsRecord(domain, qType, addrBuf, addrLen, domainMatched);
    if (domainMatched) {
        sendCustomDnsResponse(clientIP, clientPort, qType, qEndOffset, addrBuf, addrLen);
        Serial.printf("[DNS CUSTOM] %s (Type %u) -> %s\n",
                      domain.c_str(), qType, addrLen == 4 ? "IPv4" : (addrLen == 16 ? "IPv6" : "NODATA"));
        return;
    }

    // 2. Check Allowlist (immediately reply 0.0.0.0/:: for nintendo or NXDOMAIN for others)
    if (!isDomainAllowed(domain)) {
        if (domain.indexOf("nintendo") >= 0) {
            static const uint8_t zeroAddr[16] = {0};
            int zeroLen = (qType == 1) ? 4 : ((qType == 28) ? 16 : 0);
            sendCustomDnsResponse(clientIP, clientPort, qType, qEndOffset, zeroAddr, zeroLen);
            if (showBlockDns) {
                Serial.printf("[DNS BLOCK] %s (Type %u) -> %s\n",
                              domain.c_str(), qType,
                              zeroLen == 4 ? "0.0.0.0" : (zeroLen == 16 ? "::" : "NODATA"));
            }
        } else {
            sendNxDomainResponse(clientIP, clientPort, qEndOffset);
            if (showBlockDns) {
                Serial.printf("[DNS BLOCK] %s (Type %u) -> NXDOMAIN\n", domain.c_str(), qType);
            }
        }
        return;
    }

    // 3. Forward allowed query to upstream DNS if the selected upstream is up and DNS is valid
    if (upstreamIsUp() && upstreamDnsIP != IPAddress(0, 0, 0, 0)) {
        // Drain any stale upstream responses before sending a new query
        while (dnsUpstream.parsePacket() > 0) {
            dnsUpstream.read(upstreamRespBuf, sizeof(upstreamRespBuf));
        }

        uint8_t txId0 = dnsBuf[0];
        uint8_t txId1 = dnsBuf[1];

        dnsUpstream.beginPacket(upstreamDnsIP, 53);
        dnsUpstream.write(dnsBuf, len);
        dnsUpstream.endPacket();

        unsigned long startWait = millis();
        while (millis() - startWait < 300) {
            int respSize = dnsUpstream.parsePacket();
            if (respSize >= 12 && respSize <= (int)sizeof(upstreamRespBuf)) {
                int respLen = dnsUpstream.read(upstreamRespBuf, sizeof(upstreamRespBuf));
                if (upstreamRespBuf[0] == txId0 && upstreamRespBuf[1] == txId1) {
                    dnsServer.beginPacket(clientIP, clientPort);
                    dnsServer.write(upstreamRespBuf, respLen);
                    dnsServer.endPacket();

                    if (showAllowDns) {
                        logUpstreamDnsResponse(domain, qType, upstreamRespBuf, respLen);
                    }
                    return;
                }
            }
            // Keep HTTP connectivity-check server responsive while waiting
            webServer.handleClient();
            delay(1);
        }
    }
}

// Wi-Fi event handler for STA and SoftAP diagnostics
void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
    switch (event) {
        case ARDUINO_EVENT_WIFI_STA_GOT_IP:
            Serial.printf("[STA] Connected! IP: %s (Ch %d)\n",
                          WiFi.localIP().toString().c_str(), WiFi.channel());

            // Ensure modem sleep stays disabled and TX power stays at the
            // configured level after STA connects
            esp_wifi_set_ps(WIFI_PS_NONE);
            WiFi.setTxPower(TX_POWER_LEVELS[txPowerIndex]);

            // Auto-obtain upstream DNS from AP DHCP if not manually overridden
            if (upstreamDnsStr.length() == 0) {
                IPAddress dhcpDns = WiFi.dnsIP(0);
                if (dhcpDns != IPAddress(0, 0, 0, 0)) {
                    upstreamDnsIP = dhcpDns;
                    Serial.printf("[DNS] Upstream DNS from AP DHCP: %s\n", upstreamDnsIP.toString().c_str());
                } else {
                    upstreamDnsIP = IPAddress(0, 0, 0, 0);
                    Serial.println("[DNS] No DHCP DNS from AP, upstream forwarding disabled.");
                }
            }
            break;

        case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
            Serial.printf("[STA] Disconnected (reason: %d).\n", info.wifi_sta_disconnected.reason);
            naptEnabled = false;
            lastStaRetryMs = millis();
            break;

        case ARDUINO_EVENT_WIFI_AP_START:
            apStarted = true;
            Serial.println("[AP] Interface ready.");
            break;

        case ARDUINO_EVENT_WIFI_AP_STOP:
            apStarted = false;
            naptEnabled = false;
            break;

        case ARDUINO_EVENT_WIFI_AP_STACONNECTED:
            Serial.printf("[AP] Client connected (total: %u)\n", WiFi.softAPgetStationNum());
            break;

        case ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED:
            Serial.println("[AP] DHCP IP assigned to client.");
            break;

        case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:
            Serial.printf("[AP] Client disconnected (total: %u)\n", WiFi.softAPgetStationNum());
            break;

        default:
            break;
    }
}

// Nintendo connectivity-check handler for unmatched HTTP routes
void handleHttpNotFound() {
    String host = webServer.hostHeader();
    int colonIdx = host.indexOf(':');
    if (colonIdx != -1) {
        host = host.substring(0, colonIdx);
    }
    host.toLowerCase();

    Serial.printf("[HTTP] Host: %s, URI: %s\n", host.c_str(), webServer.uri().c_str());

    // Legacy connectivity test (conntest.nintendowifi.net)
    if (host == "conntest.nintendowifi.net") {
        webServer.sendHeader("Cache-Control", "no-store");
        webServer.sendHeader("X-Organization", "Nintendo");
        webServer.send(200, "text/html",
            "<html><head><title>HTML Page</title></head>"
            "<body>This is test.html page</body></html>");
        return;
    }

    // Modern connectivity tests (ctest / api endpoints)
    if (host == "ctest.cdn.nintendo.net" ||
        host == "ctest.p01.ctest.srv.nintendo.net" ||
        host == "ctest-dl-lp1.cdn.nintendo.net" ||
        host == "ctest-ul-lp1.cdn.nintendo.net" ||
        host == "api.p01.lp1.ctest.srv.nintendo.net" ||
        host == "api-ipv6.p01.lp1.ctest.srv.nintendo.net") {
        webServer.sendHeader("Cache-Control", "no-store");
        webServer.sendHeader("X-Organization", "Nintendo");
        webServer.send(200, "text/plain", "ok");
        return;
    }

    // Everything else
    webServer.send(404, "text/plain", "");
}

// Web UI: Settings page at /dns
void handleDnsPage() {
    String upStatus;
    if (upstreamMode == UPSTREAM_USB_NCM) {
        upStatus = (usbNet && usbNet->networkUp() && usbNet->linkUp())
            ? ("Connected (" + usbNet->localIP().toString() + ")")
            : "Disconnected";
    } else {
        upStatus = (WiFi.status() == WL_CONNECTED)
            ? ("Connected (" + WiFi.localIP().toString() + ", Ch " + String(WiFi.channel()) + ")")
            : "Disconnected";
    }

    String html = "<!DOCTYPE html><html lang='en'><head><meta charset='utf-8'>";
    html += "<meta name='viewport' content='width=device-width,initial-scale=1'>";
    html += "<title>ESP32-S3 SwitchBridge</title>";
    html += "<style>";
    html += "*{box-sizing:border-box}";
    html += "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;background:#0d1117;color:#e6edf3;margin:0;padding:20px 14px 40px;}";
    html += ".wrap{max-width:620px;margin:0 auto;}";
    html += "header{text-align:center;margin-bottom:18px;}";
    html += "header h2{margin:0;font-size:22px;color:#58a6ff;}";
    html += "header p{margin:4px 0 0;font-size:13px;color:#8b949e;}";
    html += ".card{background:#161b22;border:1px solid #30363d;border-radius:14px;padding:16px 18px;margin-bottom:14px;}";
    html += ".card h3{margin:0 0 12px;font-size:15px;color:#58a6ff;border-bottom:1px solid #30363d;padding-bottom:8px;}";
    html += ".status-grid{display:grid;grid-template-columns:1fr 1fr;gap:10px 16px;}";
    html += ".status-item{display:flex;flex-direction:column;gap:3px;min-width:0;}";
    html += ".status-item.full{grid-column:1/-1;}";
    html += ".status-item .k{font-size:11px;text-transform:uppercase;letter-spacing:.04em;color:#8b949e;font-weight:600;}";
    html += ".status-item .v{font-size:14px;font-weight:600;word-break:break-word;}";
    html += ".badge{display:inline-block;padding:2px 9px;border-radius:999px;font-size:12px;font-weight:600;}";
    html += ".badge.on{background:#12261e;color:#3fb950;}";
    html += ".badge.off{background:#2d1518;color:#f85149;}";
    html += "label.f{display:block;margin-bottom:12px;font-size:13px;color:#c9d1d9;}";
    html += "label.f span{display:block;font-weight:600;margin-bottom:5px;}";
    html += "input,textarea{width:100%;padding:9px 11px;border:1px solid #30363d;border-radius:8px;font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;font-size:13px;background:#0d1117;color:#e6edf3;}";
    html += "input:focus,textarea:focus{outline:none;border-color:#58a6ff;box-shadow:0 0 0 3px rgba(88,166,255,.15);background:#0d1117;}";
    html += "textarea{resize:vertical;}";
    html += "input[type='radio'],input[type='checkbox']{width:auto;margin:0 6px 0 0;vertical-align:middle;accent-color:#58a6ff;}";
    html += ".radio-row{display:flex;gap:18px;flex-wrap:wrap;margin-bottom:4px;}";
    html += ".radio-row label{display:flex;align-items:center;font-size:14px;font-weight:500;cursor:pointer;}";
    html += ".actions{display:flex;flex-wrap:wrap;gap:10px;margin-top:16px;}";
    html += "button{padding:11px 20px;border:none;border-radius:8px;font-size:14px;font-weight:600;cursor:pointer;background:#1f6feb;color:#fff;}";
    html += "button:hover{background:#388bfd;}";
    html += "button:disabled{background:#30363d;color:#8b949e;cursor:not-allowed;}";
    html += "button.sec{background:#21262d;color:#c9d1d9;}";
    html += "button.sec:hover{background:#30363d;}";
    html += "#saveMsg{display:none;padding:12px 14px;margin:14px 0;border-radius:8px;font-weight:600;background:#12261e;color:#3fb950;border:1px solid #1f6f3a;}";
    html += "code{background:#21262d;padding:1px 5px;border-radius:4px;font-size:12px;color:#e6edf3;}";
    html += ".hint{font-size:12px;color:#8b949e;margin:-6px 0 12px;}";
    html += ".sep{border:none;border-top:1px solid #30363d;margin:18px 0 16px;}";
    html += "</style></head><body><div class='wrap'>";
    html += "<header><h2>ESP32-S3 SwitchBridge</h2><p>Network relay &amp; DNS configuration</p></header>";
    html += "<div id='saveMsg'></div>";
    html += "<div class='card'>";
    html += "<h3>System Status</h3>";
    html += "<div class='status-grid'>";
    html += "<div class='status-item'><span class='k'>Upstream</span><span class='v'>" + String(upstreamMode == UPSTREAM_USB_NCM ? "USB NCM" : "WiFi STA") + "</span></div>";
    html += "<div class='status-item'><span class='k'>NAPT</span><span class='v'>" + String(naptEnabled ? "<span class='badge on'>Active</span>" : "<span class='badge off'>Inactive</span>") + "</span></div>";
    html += "<div class='status-item'><span class='k'>AP Clients</span><span class='v'>" + String(WiFi.softAPgetStationNum()) + "</span></div>";
    html += "<div class='status-item'><span class='k'>Active Upstream DNS</span><span class='v'>" + upstreamDnsIP.toString() + (upstreamDnsStr.length() == 0 ? " (Auto)" : " (Manual)") + "</span></div>";
    html += "<div class='status-item full'><span class='k'>Upstream Status</span><span class='v'>" + upStatus + "</span></div>";
    html += "</div></div>";
    html += "<form id='cfgForm' method='POST' action='/dns/save'>";
    html += "<div class='card'>";
    html += "<h3>Upstream (Internet Source)</h3>";
    html += "<div class='radio-row'>";
    html += "<label><input type='radio' name='upstream' value='sta'" + String(upstreamMode == UPSTREAM_STA ? " checked" : "") + ">WiFi</label>";
    html += "<label><input type='radio' name='upstream' value='usb'" + String(upstreamMode == UPSTREAM_USB_NCM ? " checked" : "") + ">USB</label>";
    html += "</div></div>";
    html += "<div class='card'>";
    html += "<h3>Upstream Wi-Fi (Station)</h3>";
    html += "<label class='f'><span>SSID</span><input name='sta_ssid' value='" + staSsid + "'></label>";
    html += "<label class='f'><span>Password</span><input name='sta_pass' type='password' value='" + staPass + "'></label>";
    html += "</div>";
    html += "<div class='card'>";
    html += "<h3>Relay AP</h3>";
    html += "<label class='f'><span>AP SSID</span><input name='ap_ssid' value='" + apSsid + "'></label>";
    html += "<label class='f'><span>AP Password (min 8 chars)</span><input name='ap_pass' type='password' value='" + apPass + "'></label>";
    html += "</div>";
    html += "<div class='card'>";
    html += "<h3>Radio TX Power</h3>";
    html += "<div class='radio-row'>";
    for (size_t i = 0; i < sizeof(TX_POWER_LEVELS) / sizeof(TX_POWER_LEVELS[0]); i++) {
        html += "<label><input type='radio' name='tx_power' value='" + String((int)i) + "'";
        html += String(txPowerIndex == (int)i ? " checked" : "") + ">" + TX_POWER_LABELS[i] + " dBm</label>";
    }
    html += "</div>";
    html += "<p class='hint'>Higher = better range &amp; speed, but more heat and closer to the legal limit.</p>";
    html += "</div>";
    html += "<div class='card'>";
    html += "<h3>DNS Settings (IPv4 &amp; IPv6)</h3>";
    html += "<div class='radio-row'>";
    html += "<label><input type='checkbox' name='show_allow_dns' value='1'" + String(showAllowDns ? " checked" : "") + ">show allow dns</label>";
    html += "<label><input type='checkbox' name='show_block_dns' value='1'" + String(showBlockDns ? " checked" : "") + ">show block dns</label>";
    html += "</div>";
    html += "<hr class='sep'>";
    html += "<label class='f'><span>Upstream DNS</span><input name='up_dns' placeholder='Auto (from upstream AP)' value='" + upstreamDnsStr + "'></label>";
    html += "<p class='hint'>Leave blank for Auto from AP</p>";
    html += "<hr class='sep'>";
    html += "<label class='f'><span>Custom DNS IP List</span><textarea name='custom_dns' rows='10'>" + customDnsRaw + "</textarea></label>";
    html += "<p class='hint'>Format: <code>domain</code>, <code>domain ipv4</code>, or <code>domain ipv6</code></p>";
    html += "<hr class='sep'>";
    html += "<label class='f'><span>Allowed Domains (whitelist)</span><textarea name='allowlist' rows='10'>" + allowlistRaw + "</textarea></label>";
    html += "<p class='hint'>Whitelist blocks all others; use <code>#</code> for comments</p>";
    html += "</div></form>";
    html += "<div class='card'>";
    html += "<div class='actions' style='margin-top:0;gap:40px;justify-content:center'>";
    html += "<button id='saveBtn' type='submit' form='cfgForm'>Save &amp; Reboot</button>";
    html += "<form method='POST' action='/dns/reset' onsubmit=\"return confirm('Reset Custom DNS & Allowlist to default?');\">";
    html += "<button type='submit' class='sec'>Reset DNS List to Default</button></form>";
    html += "</div>";
    html += "</div>";
    html += "<script>";
    html += "function updateUpstreamUi(){";
    html += "  var usb=document.querySelector('input[name=upstream][value=usb]').checked;";
    html += "  ['sta_ssid','sta_pass'].forEach(function(n){var el=document.querySelector('[name='+n+']');if(el)el.disabled=usb;});";
    html += "}";
    html += "document.querySelectorAll('input[name=upstream]').forEach(function(r){r.addEventListener('change',updateUpstreamUi);});";
    html += "updateUpstreamUi();";
    html += "document.getElementById('cfgForm').addEventListener('submit', function(e) {";
    html += "  e.preventDefault();";
    html += "  var btn = document.getElementById('saveBtn');";
    html += "  var msg = document.getElementById('saveMsg');";
    html += "  btn.disabled = true;";
    html += "  msg.style.display = 'block';";
    html += "  msg.textContent = 'Saving...';";
    html += "  window.scrollTo({ top: 0, behavior: 'smooth' });";
    html += "  fetch('/dns/save', { method: 'POST', body: new URLSearchParams(new FormData(this)) })";
    html += "    .then(function(r) { return r.text(); })";
    html += "    .then(function(t) { msg.textContent = t || 'Saved! Rebooting ESP32-S3...'; })";
    html += "    .catch(function() { msg.textContent = 'Saved! Rebooting ESP32-S3...'; });";
    html += "});";
    html += "</script>";
    html += "</div></body></html>";

    webServer.send(200, "text/html", html);
}

// Web UI: Save configuration at /dns/save (called via background fetch)
void handleSave() {
    if (webServer.hasArg("upstream")) {
        upstreamMode = (webServer.arg("upstream") == "usb") ? UPSTREAM_USB_NCM : UPSTREAM_STA;
    }
    if (webServer.hasArg("sta_ssid")) staSsid = webServer.arg("sta_ssid");
    if (webServer.hasArg("sta_pass")) staPass = webServer.arg("sta_pass");
    if (webServer.hasArg("ap_ssid") && webServer.arg("ap_ssid").length() > 0) apSsid = webServer.arg("ap_ssid");
    if (webServer.hasArg("ap_pass") && webServer.arg("ap_pass").length() >= 8) apPass = webServer.arg("ap_pass");
    if (webServer.hasArg("up_dns")) {
        upstreamDnsStr = webServer.arg("up_dns");
        upstreamDnsStr.trim();
    }
    if (webServer.hasArg("custom_dns")) customDnsRaw = webServer.arg("custom_dns");
    if (webServer.hasArg("allowlist")) allowlistRaw = webServer.arg("allowlist");
    showAllowDns = webServer.hasArg("show_allow_dns");
    showBlockDns = webServer.hasArg("show_block_dns");
    if (webServer.hasArg("tx_power")) {
        int idx = webServer.arg("tx_power").toInt();
        if (idx >= 0 && idx <= 2) txPowerIndex = idx;
    }

    saveConfig();
    webServer.send(200, "text/plain", "Saved! Rebooting ESP32-S3...");
    delay(1000);
    ESP.restart();
}

// Web UI: Reset DNS lists to default at /dns/reset
void handleResetDns() {
    customDnsRaw = DEFAULT_CUSTOM_DNS;
    allowlistRaw = DEFAULT_ALLOWLIST;
    prefs.begin("relay_cfg", false);
    prefs.putString("custom_dns", customDnsRaw);
    prefs.putString("allowlist", allowlistRaw);
    prefs.end();

    webServer.sendHeader("Location", "/dns");
    webServer.send(303);
}

// True when the currently selected upstream (internet source) is usable
bool upstreamIsUp() {
    if (upstreamMode == UPSTREAM_USB_NCM) {
        return usbNcmStarted && usbNet && usbNet->networkUp() && usbNet->linkUp();
    }
    return WiFi.status() == WL_CONNECTED;
}

// In USB NCM mode, read the DNS server learned from the host's DHCP server
void updateUpstreamDnsNcm() {
    if (upstreamDnsStr.length() > 0) return; // manual override wins

    const ip_addr_t* dns = dns_getserver(0);
    if (dns != nullptr && IP_IS_V4(dns) && !ip_addr_isany(dns)) {
        IPAddress d(ip4_addr_get_u32(ip_2_ip4(dns)));
        if (d != IPAddress(0, 0, 0, 0) && d != upstreamDnsIP) {
            upstreamDnsIP = d;
            Serial.printf("[DNS] Upstream DNS from USB NCM DHCP: %s\n", d.toString().c_str());
        }
    }
}

// Start the USB composite device. It always carries a CDC ACM console; when
// the upstream is USB NCM it also carries the CDC-NCM network function.
void initUsbDevice() {
    EspUsbBulkStreamConfig cdcCfg;   // defaults: 512-byte RX/TX rings
    cdcCfg.txCapacity = 2048;        // more log buffering before dropping
    if (usbConsole.configure(cdcCfg) != ESP_OK) {
        Serial.println("[USB] CDC console configure() failed.");
        return;
    }
    // Never block the main/DNS loop when the host isn't reading the console
    // (e.g. the ESP32 is plugged into a phone that only uses the NCM link).
    usbConsole.setTxTimeoutMs(0);

    EspUsbDeviceConfig identity;
    identity.vid = 0x303a;          // Espressif
    identity.manufacturer = "Espressif System";
    identity.serialNumber = "swnb-1";

    if (upstreamMode == UPSTREAM_USB_NCM) {
        usbNet = new EspUsbDeviceNet(usbDevice);
        EspUsbNetConfig cfg;
        cfg.name = "SwitchNetBridge NCM";
        if (usbNet->configure(cfg) != ESP_OK) {
            Serial.println("[NCM] configure() failed.");
            delete usbNet;
            usbNet = nullptr;
            return;
        }
        // Upstream: obtain an address from the host via DHCP and make this
        // interface the default route (the WAN side of NAPT).
        usbNet->dhcpClient(true);
        usbNet->defaultRoute(true);
        identity.pid = 0x4032;
        identity.product = "SwitchNetBridge NCM";
    } else {
        identity.pid = 0x4031;
        identity.product = "SwitchNetBridge Console";
    }

    if (!usbDevice.begin(identity)) {
        Serial.printf("[USB] device.begin() failed: %s\n", usbDevice.lastErrorName());
        return;
    }
    Serial.printf("[USB] Composite device started: %s\n",
                  upstreamMode == UPSTREAM_USB_NCM ? "CDC NCM + CDC console" : "CDC console");
}

// Start the NCM IP layer (esp_netif + DHCP client) as the upstream WAN.
void startNcmNetwork() {
    if (!usbNet) return;
    if (!usbNet->beginNetwork()) {
        Serial.println("[NCM] beginNetwork() failed.");
        return;
    }
    usbNcmStarted = true;
    Serial.println("[NCM] USB CDC-NCM upstream ready (DHCP client, default route).");
}

// Wireless STA upstream: enable NAPT between SoftAP and STA, and reconnect if needed
void loopSta() {
    if (apStarted && WiFi.status() == WL_CONNECTED && !naptEnabled) {
        if (millis() - lastNaptRetryMs >= NAPT_RETRY_INTERVAL_MS) {
            lastNaptRetryMs = millis();
            if (WiFi.AP.enableNAPT(true)) {
                naptEnabled = true;
                Serial.println("[NAPT] Enabled successfully.");
            } else {
                Serial.println("[NAPT] Failed to enable, retrying...");
            }
        }
    }

    if (staSsid.length() > 0 && WiFi.status() != WL_CONNECTED) {
        if (millis() - lastStaRetryMs >= STA_RETRY_INTERVAL_MS) {
            lastStaRetryMs = millis();
            Serial.printf("[STA] Retrying connection to %s...\n", staSsid.c_str());
            WiFi.begin(staSsid.c_str(), staPass.c_str());
        }
    }
}

// USB NCM upstream: enable NAPT between SoftAP and the USB NCM link
void loopUsbNcm() {
    if (!usbNcmStarted || !usbNet) return;

    bool up = usbNet->networkUp() && usbNet->linkUp();
    if (up != usbNcmLinkUp) {
        usbNcmLinkUp = up;
        if (up) {
            Serial.printf("[NCM] Link UP, IP: %s\n", usbNet->localIP().toString().c_str());
        } else {
            Serial.println("[NCM] Link DOWN.");
            naptEnabled = false;
        }
    }

    updateUpstreamDnsNcm();

    if (apStarted && up && !naptEnabled) {
        if (millis() - lastNaptRetryMs >= NAPT_RETRY_INTERVAL_MS) {
            lastNaptRetryMs = millis();
            if (WiFi.AP.enableNAPT(true)) {
                naptEnabled = true;
                Serial.println("[NAPT] Enabled successfully (AP <-> USB NCM).");
            } else {
                Serial.println("[NAPT] Failed to enable, retrying...");
            }
        }
    }
}

void setup() {
    loadConfig();

    // Max CPU clock gives the software NAPT/IP-forwarding path (the main
    // throughput bottleneck on ESP32) the most headroom.
    setCpuFrequencyMhz(240);

    // Start the USB composite device early so the CDC console is live for the
    // logs that follow (the host enumerates it within a few hundred ms).
    initUsbDevice();
    delay(300);

    WiFi.onEvent(onWiFiEvent);
    WiFi.persistent(false);
    WiFi.setAutoReconnect(false);
    if (upstreamMode == UPSTREAM_USB_NCM) {
        WiFi.mode(WIFI_AP);   // SoftAP only; the USB NCM link is the upstream
    } else {
        WiFi.mode(WIFI_AP_STA);
    }

    // Configure PHY parameters before connecting STA to avoid triggering a disconnect later
    // 40MHz bandwidth roughly doubles the PHY rate ceiling vs 20MHz. If the link
    // becomes unstable on a congested 2.4GHz band, revert HT40 back to HT20.
    esp_wifi_set_ps(WIFI_PS_NONE);
    if (upstreamMode == UPSTREAM_STA) {
        esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT40);
    }
    esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT40);
    WiFi.setTxPower(TX_POWER_LEVELS[txPowerIndex]);

    // Connect STA first so SoftAP can start on the exact same Wi-Fi channel
    int apChannel = 6;
    if (upstreamMode == UPSTREAM_STA && staSsid.length() > 0) {
        Serial.printf("[STA] Connecting to %s...\n", staSsid.c_str());
        WiFi.begin(staSsid.c_str(), staPass.c_str());

        unsigned long startMs = millis();
        while (WiFi.status() != WL_CONNECTED && millis() - startMs < 8000) {
            delay(100);
        }

        if (WiFi.status() == WL_CONNECTED) {
            apChannel = WiFi.channel();
            Serial.printf("[STA] Lock AP channel to %d\n", apChannel);
        } else {
            Serial.println("[STA] Initial connect timed out. Stopping scan to keep SoftAP stable.");
            WiFi.disconnect(false);
            lastStaRetryMs = millis();
        }
    }

    // Start DNS filter and upstream forwarder BEFORE the SoftAP, so clients
    // cannot associate and start querying before the filter is listening.
    dnsServer.begin(53);
    dnsUpstream.begin(5353);

    // Start Web Server (Settings mounted at /dns, Nintendo connectivity check onNotFound)
    webServer.on("/dns", HTTP_GET, handleDnsPage);
    webServer.on("/dns/save", HTTP_POST, handleSave);
    webServer.on("/dns/reset", HTTP_POST, handleResetDns);
    webServer.onNotFound(handleHttpNotFound);
    webServer.begin();
    Serial.println("[WEB] Settings page started on http://192.168.4.1/dns");

    // Configure SoftAP with itself (192.168.4.1) as Gateway and DNS Server
    WiFi.softAPConfig(apIP, apGateway, apSubnet, apDhcpStart, apIP);
    WiFi.softAP(apSsid.c_str(), apPass.c_str(), apChannel, 0, 4);

    // Explicitly set WPA2-PSK and disable PMF for Switch 2 compatibility
    wifi_config_t ap_cfg;
    esp_wifi_get_config(WIFI_IF_AP, &ap_cfg);
    ap_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap_cfg.ap.pmf_cfg.capable = false;
    ap_cfg.ap.pmf_cfg.required = false;
    esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);

    Serial.printf("[AP] Started: %s (%s, Ch %d, %sdBm, HT40, WPA2-PSK, PMF=off)\n",
                  apSsid.c_str(), apIP.toString().c_str(), apChannel,
                  TX_POWER_LABELS[txPowerIndex]);

    // Start the NCM IP layer if the USB NCM upstream is selected
    if (upstreamMode == UPSTREAM_USB_NCM) {
        startNcmNetwork();
    }
}

void loop() {
    webServer.handleClient();
    handleDnsFilter();

    if (upstreamMode == UPSTREAM_USB_NCM) {
        loopUsbNcm();
    } else {
        loopSta();
    }
}