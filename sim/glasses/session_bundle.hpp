#pragma once

// A recorded session as one file: a tar with a manifest and the inputs each
// part of the simulator consumes. The point is that a run is one path, not a
// dozen flags, and that the same bundle plays on the host, in CI and on a
// phone build.
//
//   session.tar
//     manifest.json        the session: duration, camera, and where each input is
//     camera.h264          the camera video, H.264 Annex-B (ffmpeg reads raw
//                          H.264), decoded once and split to both cores
//     imu.json             the 6-axis IMU timeline (the format imu.hpp takes)
//     sensors.json         the sensor plug-ins (sensors.hpp)
//     location.jsonl       where the wearer is: phone GPS / place, one fix per line
//     navigation.jsonl     routes and fixes the phone's maps app sends
//     network.jsonl        the phone's transactions with the internet
//     notifications.jsonl  ANCS notifications and calls, one event per line
//     scenario.txt         what the user does (the scenario script)
//
// JSONL is one JSON object per line so a session can be diffed, appended to
// with a log tool, and streamed; each file's own header documents its lines.
//
// manifest.json:
//
//   {"version":1,"name":"南京东路晚高峰","duration_s":120,"seed":1,
//    "camera":{"fps":30,"mcu_fps":1,"soc_fps":10,"width":640},
//    "video":"camera.h264",
//    "imu":"imu.json","sensors":"sensors.json",
//    "location":"location.jsonl","navigation":"navigation.jsonl",
//    "network":"network.jsonl","notifications":"notifications.jsonl",
//    "scenario":"scenario.txt"}
//
// Any input may be omitted. A path in the tar must be relative and inside it
// (no "..", no absolute paths): extracting is done by reading, never by
// writing the archive to disk.

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace agent::glasses {

struct SessionManifest {
    int version = 1;
    std::string name;
    double duration_s = 0;  // 0: until the video ends / the scenario does
    std::uint32_t seed = 1;
    struct Camera {
        std::uint32_t fps = 30, mcu_fps = 1, soc_fps = 10;
        int width = 640;
    } camera;
    std::string video;          // a member, e.g. "camera.h264"
    std::string imu;            // "imu.json"
    std::string sensors;        // "sensors.json"
    std::string location;       // "location.jsonl"
    std::string navigation;     // "navigation.jsonl"
    std::string network;        // "network.jsonl"
    std::string notifications;  // "notifications.jsonl"
    std::string scenario;       // "scenario.txt"
    // Configuration a session can carry too (they are not "content", so a
    // matching flag still wins): the filter rules and the simulated phone.
    std::string notify_rules;   // "notify_rules.json"
    std::string phone;          // "phone.json" (calendar, reminders, contacts)
};

// One member of the archive. Nothing is extracted: bytes stay here and the
// loader hands each consumer its own member.
struct SessionBundle {
    SessionManifest manifest;
    std::map<std::string, std::string> files;  // member name -> bytes

    bool has(const std::string& member) const;
    // The member's bytes (empty when absent). Null when absent.
    const std::string* file(const std::string& member) const;
    // Writes an arbitrary member to a path (the video, which ffmpeg reads
    // by name) and returns the path; empty on failure.
    bool write_member(const std::string& member, const std::string& path) const;
    // Every member's name, in archive order.
    std::vector<std::string> members() const;
};

// Parses a tar (ustar, with or without GNU long names, and pax headers) in
// memory. False with "member N: why" for a malformed archive or a path that
// escapes it. The manifest is required and must name only members present.
bool parse_session_tar(const std::string& bytes, SessionBundle& bundle, std::string& error);
bool load_session_tar(const std::string& path, SessionBundle& bundle, std::string& error);

}  // namespace agent::glasses
