#include "dlna_renderer.h"
#include "park_proxy.h"
#include "park_routes.h"

#include <expat.h>

#include <cassert>
#include <cstdio>
#include <string>

namespace {
using namespace allplay;

struct Video final : ParkVideo {
    bool permitted = true, canLoad = true;
    ParkState playback;
    std::string url;
    std::shared_ptr<ParkResources> resources;
    unsigned loads = 0;
    void permitUntil(uint64_t) override {}
    bool allowed() const override { return permitted; }
    bool load(const std::string& value, double seconds) override {
        assert(permitted);
        if (!canLoad) return false;
        ++loads;
        url = value;
        resources.reset();
        playback = {};
        playback.active = true;
        playback.position = seconds;
        return true;
    }
    bool loadWithResources(const std::string& value, double seconds,
                           std::shared_ptr<ParkResources> context) override {
        if (!load(value, seconds)) return false;
        resources = context;
        return true;
    }
    void show() override { playback.visible = true; }
    void mute(bool muted) override { playback.muted = muted; }
    void volume(unsigned level) override { playback.volume = level; }
    void play(bool yes) override {
        assert(playback.active && permitted);
        playback.playWhenReady = yes;
        playback.playing = yes && playback.prepared;
    }
    void seek(double seconds) override { playback.position = seconds; }
    void stop() override { playback = {}; url.clear(); resources.reset(); }
    ParkState state() const override { return playback; }
};

void validXml(const std::string& data) {
    auto p = XML_ParserCreateNS("UTF-8", '|');
    assert(p && XML_Parse(p, data.data(), int(data.size()), XML_TRUE) == XML_STATUS_OK);
    XML_ParserFree(p);
}
bool has(const std::string& data, const std::string& value) {
    return data.find(value) != data.npos;
}

const std::string avt = "AVTransport", rcs = "RenderingControl", cm = "ConnectionManager";
const std::string path = "/dlna/AVTransport/control";
const std::string current = "<CurrentURI>https://media.bilivideo.com/v.mp4?a=1&amp;b=2</CurrentURI>"
    "<CurrentURIMetaData>&lt;DIDL-Lite&gt;标题&amp;amp;副标题&lt;/DIDL-Lite&gt;</CurrentURIMetaData>";
const std::string next = "<NextURI><![CDATA[https://media.bilivideo.com/next.m3u8?a=1&b=2]]></NextURI>"
    "<NextURIMetaData><![CDATA[<DIDL-Lite>Next</DIDL-Lite>]]></NextURIMetaData>";

std::string serviceUrn(const std::string& service) { return "urn:schemas-upnp-org:service:" + service + ":1"; }
std::string packet(const std::string& service, const std::string& action, const std::string& args = {}) {
    return "<soap:Envelope xmlns:soap=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<soap:Header/><soap:Body><u:" + action + " xmlns:u=\"" + serviceUrn(service) + "\">" +
        (service == cm ? "" : "<InstanceID>0</InstanceID>") + args +
        "</u:" + action + "></soap:Body></soap:Envelope>";
}
std::string invoke(DlnaRenderer& r, const std::string& service, const std::string& action,
                   const std::string& args = {}, int error = 0) {
    auto header = serviceUrn(service) + "#" + action;
    if (service == avt) header = "\"" + header + "\"";
    const auto result = r.soap("/dlna/" + service + "/control", header, packet(service, action, args));
    validXml(result.body);
    if (error) {
        assert(result.reason && result.upnpCode == unsigned(error));
        assert(result.status == 500 && has(result.body, "<errorCode>" + std::to_string(error) + "</errorCode>"));
    } else {
        if (result.status != 200) std::fprintf(stderr, "Action %s failed\n", action.c_str());
        assert(result.status == 200 && has(result.body, action + "Response"));
    }
    return result.body;
}

void descriptions() {
    Video v;
    DlnaRenderer r(v);
    auto doc = r.description("/description.xml","example","AllPlay <TV> & \"投屏\"");
    validXml(doc);
    assert(has(doc,"<UDN>uuid:example</UDN>") && has(doc, "MediaRenderer:1"));
    assert(has(doc,"AllPlay &lt;TV&gt; &amp; &quot;投屏&quot;"));
    assert(r.description("/missing","").empty());
    for (const auto& name : {avt,rcs,cm}) {
        auto base = "/dlna/" + name;
        assert(has(doc, serviceUrn(name)) && has(doc, base + ".xml"));
        assert(has(doc, base + "/control") && has(doc, base + "/event"));
        auto scpd = r.description(base + ".xml","");
        validXml(scpd);
        assert(has(scpd,"<actionList>") && has(scpd,"<serviceStateTable>"));
        assert(r.service(base + "/control") == name && r.service(base + "/event") == name);
        auto event = r.event(base + "/event");
        validXml(event);
        assert(has(event, "e:propertyset") && has(event, name == cm ? "SinkProtocolInfo" : "LastChange"));
    }
    assert(r.event(path).empty() && r.service("/dlna/Other/event").empty());
    auto info = invoke(r,cm,"GetProtocolInfo");
    assert(has(info,"http-get:*:video/mp4:*") && has(info,"application/vnd.apple.mpegurl"));
    assert(has(info,"http-get:*:video/x-flv:*") && has(info,"http-get:*:video/flv:*"));
    assert(has(invoke(r,cm,"GetCurrentConnectionIDs"),"<ConnectionIDs>0</ConnectionIDs>"));
    assert(has(invoke(r,cm,"GetCurrentConnectionInfo","<ConnectionID>0</ConnectionID>"),"<Direction>Input"));
    invoke(r,cm,"GetCurrentConnectionInfo","<ConnectionID>5</ConnectionID>",706);
    assert(has(invoke(r,avt,"GetDeviceCapabilities"),"NETWORK"));
    assert(has(invoke(r,avt,"GetTransportSettings"),"NORMAL"));
}

void playback() {
    Video v;
    DlnaRenderer r(v);
    assert(has(invoke(r,avt,"GetTransportInfo"),"NO_MEDIA_PRESENT"));
    invoke(r,avt,"Play","",701);
    invoke(r,rcs,"SetVolume","<Channel>Master</Channel><DesiredVolume>37</DesiredVolume>");
    invoke(r,rcs,"SetMute","<DesiredMute>true</DesiredMute>");
    assert(has(invoke(r,rcs,"GetVolume"),"<CurrentVolume>37"));
    assert(has(invoke(r,rcs,"GetMute"),"<CurrentMute>1"));
    assert(has(r.event("/dlna/RenderingControl/event"),"val=&quot;37&quot;"));
    invoke(r,avt,"SetAVTransportURI",current);
    assert(has(invoke(r,avt,"GetTransportInfo"),"STOPPED"));
    invoke(r,avt,"SetNextAVTransportURI",next);
    auto info = invoke(r,avt,"GetMediaInfo");
    assert(has(info,current) && has(info,"next.m3u8?a=1&amp;b=2") && has(info,"&lt;DIDL-Lite&gt;Next"));
    invoke(r,avt,"Seek","<Unit>REL_TIME</Unit><Target>0:01:02.50</Target>");
    assert(v.loads == 0);
    invoke(r,avt,"Play","<Speed>1</Speed>");
    assert(v.loads == 1 && v.url == "https://media.bilivideo.com/v.mp4?a=1&b=2");
    assert(v.playback.position == 62.5 && v.playback.volume == 37 && v.playback.muted);
    assert(has(invoke(r,avt,"GetTransportInfo"),"TRANSITIONING"));
    v.playback.duration = 3723;
    v.playback.playing = v.playback.prepared = true;
    assert(has(invoke(r,avt,"GetTransportInfo"),"PLAYING"));
    auto before = r.event("/dlna/AVTransport/event");
    validXml(before);
    assert(has(before,"PLAYING") && has(before,"v.mp4?a=1&amp;amp;b=2"));
    v.playback.position = 77.1;
    assert(before == r.event("/dlna/AVTransport/event"));
    auto pos = invoke(r,avt,"GetPositionInfo");
    assert(has(pos,"<RelTime>00:01:17") && has(pos,"<TrackDuration>01:02:03"));
    invoke(r,avt,"Pause");
    assert(has(invoke(r,avt,"GetTransportInfo"),"PAUSED_PLAYBACK") && !v.playback.playWhenReady);
    invoke(r,avt,"Seek","<Unit>ABS_TIME</Unit><Target>00:15:17</Target>");
    assert(v.playback.position == 917 && !v.playback.playWhenReady);
    invoke(r,avt,"Play");
    assert(v.loads == 1);
    invoke(r,rcs,"SetMute","<DesiredMute>0</DesiredMute>");
    assert(!v.playback.muted);
    v.playback.active = false;
    v.playback.playWhenReady = false;
    v.playback.position = v.playback.duration;
    r.tick();
    assert(v.loads == 2 && v.url == "https://media.bilivideo.com/next.m3u8?a=1&b=2");
    assert(v.playback.playWhenReady && v.playback.volume == 37 && !v.playback.muted);
    assert(!has(invoke(r,avt,"GetMediaInfo"),"v.mp4"));
    invoke(r,avt,"Stop");
    assert(!v.playback.active && has(invoke(r,avt,"GetTransportInfo"),"STOPPED"));
    invoke(r,avt,"SetAVTransportURI","<CurrentURI/>");
    assert(has(invoke(r,avt,"GetTransportInfo"),"NO_MEDIA_PRESENT"));
}

void safety() {
    Video v;
    DlnaRenderer r(v);
    for (const auto* uri : {"file:///test","rtsp://host.test/v","http://localhost/v","http://127.0.0.1:8090/v",
             "http://[::1]/v","https://172.22.0.1/v","http://169.254.169.254/v","https://tv.local/v",
             "https://u:p@cdn.example.org/v","https://cdn.example.org:444/v","https://cdn.example.org/v x"}) {
        invoke(r,avt,"SetAVTransportURI","<CurrentURI>" + std::string(uri) + "</CurrentURI>",714);
    }
    assert(v.loads == 0);
    invoke(r,avt,"SetAVTransportURI",current);
    invoke(r,avt,"SetNextAVTransportURI",next);
    v.permitted = false;
    r.tick();
    invoke(r,avt,"SetAVTransportURI",current,701);
    v.permitted = true;
    invoke(r,avt,"Play","",701);
    assert(!has(invoke(r,avt,"GetMediaInfo"),"bilivideo"));
    invoke(r,avt,"SetAVTransportURI",current);
    invoke(r,avt,"Play");
    invoke(r,avt,"SetNextAVTransportURI",next);
    v.permitted = false;
    r.tick();
    assert(!v.playback.active && !has(r.event("/dlna/AVTransport/event"),"bilivideo"));
    v.permitted = true;
    invoke(r,avt,"Play","",701);
    assert(v.loads == 1);
    invoke(r,avt,"SetAVTransportURI",current);
    invoke(r,avt,"Play");
    invoke(r,avt,"SetNextAVTransportURI",next);
    v.playback = {};
    v.playback.error = -1;
    r.tick();
    assert(v.loads == 2 && has(invoke(r,avt,"GetTransportInfo"),"ERROR_OCCURRED"));
    invoke(r,avt,"Stop");
    invoke(r,avt,"Next");
    assert(!v.playback.active && v.loads == 2);
    v.canLoad = false;
    invoke(r,avt,"Play","",701);
    assert(!has(invoke(r,avt,"GetMediaInfo"),"bilivideo"));

    auto shared = std::make_shared<Video>();
    ParkRoutes routes(shared);
    DlnaRenderer dlna(*routes.dlna);
    invoke(dlna,avt,"SetAVTransportURI",current);
    invoke(dlna,avt,"Play");
    invoke(dlna,avt,"SetNextAVTransportURI",next);
    assert(routes.airplay->load("https://video.example.org/new.mp4", 0));
    dlna.tick();
    invoke(dlna,avt,"Stop");
    invoke(dlna,avt,"Play","",701);
    assert(shared->loads == 2 && shared->url == "https://video.example.org/new.mp4");
}

void phoneMedia() {
    auto player = std::make_shared<Video>();
    ParkRoutes routes(player);
    DlnaRenderer unpaired(*routes.dlna), r(*routes.dlna, "192.168.22.17", "192.168.22.2");
    const std::string item = "<CurrentURI>http://192.168.22.17:8654/video.mp4?a=1&amp;b=2</CurrentURI>";
    invoke(unpaired,avt,"SetAVTransportURI",item,714);
    for (const auto* uri : {"http://192.168.22.2:8654/v","http://192.168.22.18:8654/v",
                            "http://192.168.22.17/v","http://192.168.22.17:80/v",
                            "http://user@192.168.22.17:8654/v","http://localhost:8654/v"}) {
        invoke(r,avt,"SetAVTransportURI","<CurrentURI>" + std::string(uri) + "</CurrentURI>",714);
    }
    invoke(r,avt,"SetAVTransportURI",item);
    invoke(r,avt,"Seek","<Unit>REL_TIME</Unit><Target>00:00:12</Target>");
    assert(player->loads == 0);
    invoke(r,avt,"Play");
    assert(player->url == "http://192.168.22.17:8654/video.mp4?a=1&b=2");
    assert(player->playback.position == 12 && player->resources && player->resources->phoneMedia);
    assert(player->resources->phoneMedia->matches(player->url));
    assert(!player->resources->phoneMedia->matches("http://192.168.22.17:8765/next.m3u8"));
    std::weak_ptr<ParkResources> previous = player->resources;
    invoke(r,avt,"SetNextAVTransportURI",next);
    invoke(r,avt,"Next");
    assert(player->loads == 2 && !player->resources && previous.expired());
    invoke(r,avt,"SetNextAVTransportURI","<NextURI>http://192.168.22.17:8765/next.m3u8</NextURI>");
    invoke(r,avt,"Next");
    assert(player->loads == 3 && player->resources && player->resources->phoneMedia);
    assert(player->resources->phoneMedia->matches("http://192.168.22.17:8765/chunk.ts"));
    assert(!player->resources->phoneMedia->matches("http://192.168.22.17:8654/chunk.ts"));
    previous = player->resources;
    player->permitted = false;
    r.tick();
    assert(previous.expired() && !has(invoke(r,avt,"GetMediaInfo"),"192.168."));
    player->permitted = true;
    invoke(r,avt,"Play","",701);
}

void compatibility() {
    Video v;
    DlnaRenderer r(v, "192.168.22.17", "192.168.22.2");
    const std::string raw = "<CurrentURI>https://media.bilivideo.com/v.mp4?a=1&b=2&amp;c=3&#38;d=4&x_2=a</CurrentURI>";
    const std::string didl = "<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\">"
        "<item><res>https://media.bilivideo.com/alternate.mp4?a=1&amp;b=2</res></item></DIDL-Lite>";
    const auto inlineMetadata = "<CurrentURIMetadata>" + didl + "</CurrentURIMetadata>";
    invoke(r,avt,"SetAVTransportURI",raw + inlineMetadata + "<v:X_Client xmlns:v=\"urn:vendor\">1</v:X_Client>");
    invoke(r,avt,"Play");
    assert(v.url == "https://media.bilivideo.com/v.mp4?a=1&b=2&c=3&d=4&x_2=a");
    invoke(r,avt,"SetNextAVTransportURI","<NextURI>https://media.bilivideo.com/t.mp4?i=0&q=1</NextURI>"
           "<NextURIMetadata>title</NextURIMetadata>");
    assert(has(invoke(r,avt,"GetMediaInfo"),"<NextURIMetaData>title"));
    invoke(r,avt,"Next");
    assert(v.url == "https://media.bilivideo.com/t.mp4?i=0&q=1");
    const auto header = serviceUrn(avt) + "#SetAVTransportURI";
    auto result = [&](const std::string& args) {
        return r.soap(path,header,packet(avt,"SetAVTransportURI",args));
    };
    auto reason = [&](const std::string& uri, const std::string& expected, const std::string& metadata = {}) {
        auto reply = result("<CurrentURI>" + uri + "</CurrentURI>" + metadata);
        assert(reply.status == 500 && reply.upnpCode == 714 && reply.reason && reply.reason == expected);
        assert(!has(reply.body,uri));
        return reply.publicDidlResource;
    };
    assert(reason("bilibili://projection?x=1&y=2","bili_projection",inlineMetadata));
    auto withVideo = didl;
    withVideo.replace(withVideo.find("<res>"), 5, "<res protocolInfo=\"http-get:*:video/mp4:*\">");
    invoke(r,avt,"SetAVTransportURI","<CurrentURI>bilibili://projection</CurrentURI>"
           "<CurrentURIMetaData><![CDATA[" + withVideo + "]]></CurrentURIMetaData>");
    invoke(r,avt,"Play");
    assert(v.url == "https://media.bilivideo.com/alternate.mp4?a=1&b=2");
    assert(reason("bilibili://projection","bili_projection",
        "<CurrentURIMetaData><![CDATA[" + didl + "]]></CurrentURIMetaData>"));
    assert(!reason("bilibili://projection","bili_projection",
        "<CurrentURIMetadata><![CDATA[<DIDL-Lite><item><res>http://192.168.22.2/v</res>"
        "</item></DIDL-Lite>]]></CurrentURIMetadata>"));
    assert(!reason("file:///private","non_http"));
    assert(!reason("http://192.168.22.18:8989/v","paired_ip_wrong"));
    assert(!reason("http://192.168.22.17:80/v","port"));
    assert(!reason("http://127.0.0.1/v","network"));
    assert(!reason("https://user@media.bilivideo.com/v","other"));
    assert(!reason("https://media.bilivideo.com/" + std::string(8200,'a'),"uri_length"));
    assert(result(inlineMetadata).publicDidlResource);
    assert(result(raw + "<CurrentURIMetadata>a&b=2</CurrentURIMetadata>").status == 500);
    assert(result(raw + "<CurrentURIMetadata><unexpected/></CurrentURIMetadata>").status == 500);
    assert(result(raw + "<CurrentURIMetadata/><CurrentURIMetaData/>").status == 500);
    assert(result("<Extra>https://media.bilivideo.com/v.mp4</Extra>").upnpCode == 402);
    assert(result(raw + "<CurrentUri>https://media.bilivideo.com/other.mp4</CurrentUri>").upnpCode == 402);
    assert(result(raw + "<instanceid>0</instanceid>").upnpCode == 402);
    assert(result("<CurrentUri>http://localhost/v.mp4</CurrentUri><Hints/>").upnpCode == 714);
    assert(result("<CurrentURI>https://media.bilivideo.com/v?a=1&unknown;&b=2</CurrentURI>").status == 500);
    assert(result("<CurrentURI>https://media.bilivideo.com/v?a=1&b=2</NextURI>").status == 500);
    const auto dtd = r.soap(path,header,"<!DOCTYPE a [<!ENTITY b 'x'>]>" + packet(avt,"SetAVTransportURI",raw));
    assert(dtd.status == 500 && std::string(dtd.reason) == "xml_dtd");
    assert(v.loads == 3 && v.playback.active);
    assert(result("<CurrentUri>https://media.bilivideo.com/v.mp4</CurrentUri>"
                  "<StartTime>12</StartTime><Extra>unused</Extra><CurrentUriMetadata/>").status == 200);
    invoke(r,avt,"Play");
    assert(v.url == "https://media.bilivideo.com/v.mp4" && v.playback.position == 0);
}

void invalidRequests() {
    Video v;
    DlnaRenderer r(v);
    invoke(r,avt,"Unknown","",401);
    invoke(r,rcs,"SetVolume","<DesiredVolume>101</DesiredVolume>",402);
    invoke(r,rcs,"SetMute","<DesiredMute>2</DesiredMute>",402);
    invoke(r,avt,"SetAVTransportURI",current + "<CurrentURI>duplicate</CurrentURI>",402);
    invoke(r,avt,"SetAVTransportURI","<CurrentURI><a>nested</a></CurrentURI>",402);
    auto header = serviceUrn(avt) + "#SetAVTransportURI";
    auto message = packet(avt,"SetAVTransportURI",current);
    assert(r.soap(path,header,"<!DOCTYPE a [<!ENTITY b 'ignored'>]>" + message).status == 500);
    assert(r.soap(path,header,packet(avt,"Play")).status == 500);
    assert(r.soap(path,header,message + message).status == 500);
    assert(r.soap(path,header,std::string(129 * 1024,'x')).status == 500);
    assert(has(invoke(r,avt,"GetTransportInfo"),"NO_MEDIA_PRESENT"));
    invoke(r,avt,"SetAVTransportURI",current);
    invoke(r,avt,"Play","<Speed>2</Speed>",717);
    invoke(r,avt,"Seek","<Unit>TRACK_NR</Unit><Target>1</Target>",710);
    for (auto* t : {"","-1:01:01","12:60:00","00:00:61","00:10:10x","168:00:00.5"})
        invoke(r,avt,"Seek","<Unit>REL_TIME</Unit><Target>" + std::string(t) + "</Target>",711);
    assert(v.loads == 0);
}
} // namespace

int main() {
    descriptions();
    playback();
    safety();
    phoneMedia();
    compatibility();
    invalidRequests();
}
