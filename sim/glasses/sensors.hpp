#pragma once

// Sensors as plug-ins: the core does not know what an IMU, a thermometer, an
// ambient-light sensor or the SoC's die temperature is. A sensor has an id,
// a domain (always-on MCU vs SoC only while awake) and a tick() that
// publishes fixed-shape readings on a SensorBus. Scenario commands, the
// viewer and the report read the bus; apps read the latest reading by id
// (McuContext::sensor / SocContext::sensor).
//
// The IMU (imu.hpp) is one such plug-in: besides its generic reading it
// keeps typed callbacks (raw samples, sounds, wear) for the classifier and
// the camera, because a per-second reading cannot carry 50 Hz samples.
//
// Config (docs/sensors.md):
//
//   --sensors FILE.json
//   {"sensors":[
//     {"kind":"temperature","id":"temperature","name":"镜腿温度","domain":"mcu",
//      "value":31,"timeline":[{"t":0,"value":24},{"t":30,"value":36}]},
//     {"kind":"temperature","id":"soc_temperature","name":"SoC 温度","domain":"soc","value":42}
//   ]}
//
// A sensor's own commands are scenario lines that start with its id, e.g.
// "temperature set 36.5" or "soc_temperature set 55" — dispatched by
// GlassesSimulator without knowing the kind.
//
// Adding a sensor kind: add a KindInfo row, implement SensorSource, and add
// the branch in make_sensor(); nothing else in the simulation changes.

#include "sim_types.hpp"

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace agent::glasses {

// Where a sensor lives and when it is read: the MCU is always on; the SoC
// runs its own sensors only while awake.
enum class SensorDomain : std::uint8_t { mcu, soc };

const char* sensor_domain_id(SensorDomain domain) noexcept;
const char* sensor_domain_zh(SensorDomain domain) noexcept;
bool parse_sensor_domain(const std::string& name, SensorDomain& domain) noexcept;

// One reading, fixed shape: up to four numbers and an optional label. A
// thermometer is one value; a barometer is pressure and temperature; the
// IMU's activity is text with the classifier's confidence as the number.
struct SensorReading {
    std::string id;     // "temperature"
    std::string name;   // "温度"
    std::string unit;   // "°C", empty when there are no numbers
    SimTime t = 0;
    std::array<float, 4> value{};
    std::uint8_t count = 0;  // channels used
    std::string text;        // an optional label, e.g. "步行"
    bool valid = false;

    float first() const { return count == 0 ? 0.0f : value[0]; }
    // "36.5 °C", "1013.0 / 24.0 hPa", or the text when there are no numbers.
    std::string display() const;
};

class SensorBus;

// One sensor. tick() is called once per virtual millisecond while the
// domain is powered; publish what is due (most sensors once a second).
class SensorSource {
public:
    virtual ~SensorSource() = default;
    virtual const char* id() const = 0;
    virtual SensorDomain domain() const = 0;
    virtual void tick(SimTime now, SensorBus& bus) = 0;
    // A console / scenario command addressed to this sensor ("set 36.5").
    // With a message set it is reported to the user; otherwise applied.
    virtual bool command(SimTime now, const std::string& verb, const std::string& args,
                         std::string& error) {
        (void)now;
        (void)verb;
        (void)args;
        error = std::string(id()) + " 不接受命令";
        return false;
    }
    // The latest reading the source published (invalid before the first tick).
    const SensorReading& reading() const { return last_reading_; }

protected:
    SensorReading last_reading_;
};

// The sensors of one domain and the listeners that want their readings.
class SensorBus {
public:
    using Listener = std::function<void(const SensorReading&)>;

    // Takes ownership. A second sensor with the same id replaces the first.
    SensorSource* add(std::unique_ptr<SensorSource> source);
    bool remove(const std::string& id);
    SensorSource* find(const std::string& id) const;
    bool empty() const { return sources_.empty(); }
    // Calls every source's tick().
    void tick(SimTime now);
    // Sources publish through this; the bus keeps the latest by id and
    // notifies the listeners subscribed to that id.
    void publish(SensorReading reading);
    void subscribe(const std::string& id, Listener listener) {
        listeners_.emplace_back(id, std::move(listener));
    }
    const SensorReading* latest(const std::string& id) const;
    // The latest reading of every sensor that published one, by id order.
    std::vector<SensorReading> snapshot() const;
    const std::vector<std::unique_ptr<SensorSource>>& sources() const { return sources_; }

private:
    std::vector<std::unique_ptr<SensorSource>> sources_;
    std::vector<std::pair<std::string, Listener>> listeners_;
    std::map<std::string, SensorReading> latest_;
};

// A sensor from config: the kind names the plug-in, the rest is its settings.
// A timeline overrides `value` from its times on, step by step.
struct SensorSpec {
    std::string kind = "temperature";  // the plug-in
    std::string id = "temperature";    // its id on the bus (commands use it)
    std::string name;                  // default: the kind's name
    std::string unit;                  // default: the kind's unit
    SensorDomain domain = SensorDomain::mcu;
    SimTime period_ms = 1000;
    float value = 25.0f;  // temperature: °C
    std::vector<std::pair<SimTime, float>> timeline;  // (t, value), sorted
};

bool parse_sensors_json(const std::string& text, std::vector<SensorSpec>& specs, std::string& error);
bool load_sensors_json(const std::string& path, std::vector<SensorSpec>& specs, std::string& error);
// Builds the sensor named by spec.kind; unknown kinds are an error.
std::unique_ptr<SensorSource> make_sensor(const SensorSpec& spec, std::string& error);
// The kinds make_sensor() accepts.
const std::vector<const char*>& sensor_kinds();

// A thermometer: one value a timeline or a command moves. The first non-IMU
// sensor, and the template for barometers, light sensors and the like.
class ThermometerSensor final : public SensorSource {
public:
    explicit ThermometerSensor(SensorSpec spec, SensorDomain domain);
    const char* id() const override { return spec_.id.c_str(); }
    SensorDomain domain() const override { return domain_; }
    void tick(SimTime now, SensorBus& bus) override;
    bool command(SimTime now, const std::string& verb, const std::string& args,
                 std::string& error) override;
    float value(SimTime now) const;

private:
    SensorSpec spec_;
    SensorDomain domain_;
    SimTime next_ = 0;
    bool started_ = false;
};

}  // namespace agent::glasses
