#import "AGTPhoneSensors.h"

#import <TargetConditionals.h>

#if TARGET_OS_IOS
#import <CoreLocation/CoreLocation.h>
#import <CoreMotion/CoreMotion.h>
#import <Foundation/Foundation.h>
#import <MapKit/MapKit.h>
#import <UIKit/UIKit.h>

#include <cmath>
#include <deque>
#include <mutex>
#include <string>

namespace {

std::string utf8(NSString* s) { return s != nil ? std::string(s.UTF8String ?: "") : std::string(); }

// MapKit point-of-interest categories, in Chinese.
std::string category_zh(MKPointOfInterestCategory c) {
    if (c == nil) return {};
    NSDictionary<MKPointOfInterestCategory, NSString*>* names = @{
        MKPointOfInterestCategoryCafe : @"咖啡店",
        MKPointOfInterestCategoryRestaurant : @"餐厅",
        MKPointOfInterestCategoryBakery : @"面包店",
        MKPointOfInterestCategoryStore : @"商店",
        MKPointOfInterestCategoryFoodMarket : @"超市",
        MKPointOfInterestCategoryPharmacy : @"药店",
        MKPointOfInterestCategoryHospital : @"医院",
        MKPointOfInterestCategoryPublicTransport : @"公交/地铁站",
        MKPointOfInterestCategoryAirport : @"机场",
        MKPointOfInterestCategoryParking : @"停车场",
        MKPointOfInterestCategoryGasStation : @"加油站",
        MKPointOfInterestCategoryHotel : @"酒店",
        MKPointOfInterestCategoryMuseum : @"博物馆",
        MKPointOfInterestCategoryPark : @"公园",
        MKPointOfInterestCategorySchool : @"学校",
        MKPointOfInterestCategoryUniversity : @"大学",
        MKPointOfInterestCategoryBank : @"银行",
        MKPointOfInterestCategoryATM : @"ATM",
        MKPointOfInterestCategoryLibrary : @"图书馆",
        MKPointOfInterestCategoryFitnessCenter : @"健身房",
        MKPointOfInterestCategoryMovieTheater : @"电影院",
    };
    return utf8(names[c] ?: @"");
}

}  // namespace

// The Objective-C side: delegate callbacks on the main queue fill a snapshot
// guarded by a mutex.
@interface AGTPhoneSensorDelegate : NSObject <CLLocationManagerDelegate>
- (void)start;
- (agent::link::PhoneSnapshot)snapshot;
@end

@implementation AGTPhoneSensorDelegate {
    CLLocationManager* _location;
    CLGeocoder* _geocoder;
    CMMotionActivityManager* _activity;
    CMAltimeter* _altimeter;
    std::mutex _mutex;
    agent::link::PhoneSnapshot _snap;
    CLLocation* _geocodedAt;
    NSDate* _geocodedTime;
    std::deque<std::pair<double, double>> _altitudes;  // (time, relative altitude m)
    BOOL _started;
    BOOL _poiFound;  // main queue: a nearby point of interest named this spot
}

- (void)start {
    if (_started) return;
    _started = YES;
    dispatch_async(dispatch_get_main_queue(), ^{
        self->_location = [[CLLocationManager alloc] init];
        self->_location.delegate = self;
        self->_location.desiredAccuracy = kCLLocationAccuracyNearestTenMeters;
        self->_location.distanceFilter = 10;
        [self->_location requestWhenInUseAuthorization];
        [self->_location startUpdatingLocation];
        self->_geocoder = [[CLGeocoder alloc] init];
        if ([CMMotionActivityManager isActivityAvailable]) {
            self->_activity = [[CMMotionActivityManager alloc] init];
            [self->_activity startActivityUpdatesToQueue:[NSOperationQueue mainQueue]
                                             withHandler:^(CMMotionActivity* a) { [self onActivity:a]; }];
        }
        if ([CMAltimeter isRelativeAltitudeAvailable]) {
            self->_altimeter = [[CMAltimeter alloc] init];
            [self->_altimeter startRelativeAltitudeUpdatesToQueue:[NSOperationQueue mainQueue]
                                                      withHandler:^(CMAltitudeData* d, NSError*) {
                                                          if (d != nil) [self onAltitude:d];
                                                      }];
        }
#if TARGET_OS_IOS
        [UIDevice currentDevice].batteryMonitoringEnabled = YES;
#endif
    });
}

- (void)onActivity:(CMMotionActivity*)a {
    if (a == nil) return;
    const char* name = a.automotive ? "automotive"
                       : a.cycling  ? "cycling"
                       : a.running  ? "running"
                       : a.walking  ? "walking"
                       : a.stationary ? "stationary"
                                      : "";
    const int confidence = a.confidence == CMMotionActivityConfidenceHigh     ? 90
                           : a.confidence == CMMotionActivityConfidenceMedium ? 60
                                                                              : 30;
    std::lock_guard<std::mutex> lock(_mutex);
    _snap.activity = name;
    _snap.activity_confidence = confidence;
}

- (void)onAltitude:(CMAltitudeData*)d {
    const double now = [NSDate date].timeIntervalSince1970;
    const double altitude = d.relativeAltitude.doubleValue;
    _altitudes.emplace_back(now, altitude);
    while (!_altitudes.empty() && now - _altitudes.front().first > 300) _altitudes.pop_front();
    std::lock_guard<std::mutex> lock(_mutex);
    _snap.has_pressure = true;
    _snap.pressure_kpa = d.pressure.floatValue;
    _snap.altitude_change_m = static_cast<float>(altitude - _altitudes.front().second);
}

- (void)locationManager:(CLLocationManager*)manager didUpdateLocations:(NSArray<CLLocation*>*)locations {
    CLLocation* loc = locations.lastObject;
    if (loc == nil || loc.horizontalAccuracy < 0) return;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _snap.has_location = true;
        _snap.latitude = loc.coordinate.latitude;
        _snap.longitude = loc.coordinate.longitude;
        _snap.accuracy_m = static_cast<float>(loc.horizontalAccuracy);
        _snap.speed_kmh = loc.speed >= 0 ? static_cast<float>(loc.speed * 3.6) : -1.0f;
        _snap.course_deg = loc.course >= 0 ? static_cast<float>(loc.course) : -1.0f;
    }
    // Reverse geocoding and the nearest point of interest, rate-limited.
    const BOOL moved = _geocodedAt == nil || [loc distanceFromLocation:_geocodedAt] > 100;
    const BOOL stale = _geocodedTime == nil || -[_geocodedTime timeIntervalSinceNow] > 120;
    if ((!moved && !stale) || _geocoder.isGeocoding) return;
    [self lookUp:loc attempt:0];
}

// Main queue. A failed lookup (no network yet, throttled) is retried a few
// times: a still phone may not report a new location for a long time.
- (void)lookUp:(CLLocation*)loc attempt:(int)attempt {
    _geocodedAt = loc;
    _geocodedTime = [NSDate date];
    [_geocoder reverseGeocodeLocation:loc
                    completionHandler:^(NSArray<CLPlacemark*>* marks, NSError*) {
                        CLPlacemark* p = marks.firstObject;
                        if (p == nil) {
                            if (attempt < 3) {
                                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC),
                                               dispatch_get_main_queue(), ^{
                                                   if (!self->_geocoder.isGeocoding) [self lookUp:loc attempt:attempt + 1];
                                               });
                            } else {
                                self->_geocodedAt = nil;  // try again on the next location update
                            }
                            return;
                        }
                        std::string locality = utf8(p.locality);
                        if (p.subLocality.length > 0) locality += utf8(p.subLocality);
                        std::lock_guard<std::mutex> lock(self->_mutex);
                        // A point of interest found nearby names the place better.
                        if (!self->_poiFound) {
                            self->_snap.place = utf8(p.areasOfInterest.firstObject ?: p.name);
                        }
                        self->_snap.locality = locality;
                        self->_snap.country = utf8(p.country);
                    }];
    if (attempt > 0) return;
    _poiFound = NO;  // a new spot; the old point of interest no longer applies
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _snap.place_category.clear();
    }
    MKLocalPointsOfInterestRequest* poi =
        [[MKLocalPointsOfInterestRequest alloc] initWithCenterCoordinate:loc.coordinate radius:60];
    MKLocalSearch* search = [[MKLocalSearch alloc] initWithPointsOfInterestRequest:poi];
    [search startWithCompletionHandler:^(MKLocalSearchResponse* response, NSError*) {
        MKMapItem* item = response.mapItems.firstObject;
        if (item == nil || item.name.length == 0) return;
        self->_poiFound = YES;
        std::lock_guard<std::mutex> lock(self->_mutex);
        self->_snap.place = utf8(item.name);
        self->_snap.place_category = category_zh(item.pointOfInterestCategory);
    }];
}

- (void)locationManager:(CLLocationManager*)manager didFailWithError:(NSError*)error {
}

- (agent::link::PhoneSnapshot)snapshot {
    agent::link::PhoneSnapshot s;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        s = _snap;
    }
    NSDateFormatter* f = [[NSDateFormatter alloc] init];
    f.locale = [NSLocale localeWithLocaleIdentifier:@"zh_CN"];
    f.dateFormat = @"EEEE HH:mm";
    s.local_time = utf8([f stringFromDate:[NSDate date]]);
#if TARGET_OS_IOS
    const float level = [UIDevice currentDevice].batteryLevel;
    s.battery_percent = level >= 0 ? static_cast<int>(std::lround(level * 100)) : -1;
#endif
    return s;
}

@end

namespace agent::apple {

struct PhoneSensors::Impl {
    AGTPhoneSensorDelegate* delegate = [[AGTPhoneSensorDelegate alloc] init];
};

PhoneSensors::PhoneSensors() : impl_(std::make_unique<Impl>()) {}
PhoneSensors::~PhoneSensors() = default;

bool PhoneSensors::read(link::PhoneSnapshot& snapshot) {
    @autoreleasepool {
        [impl_->delegate start];
        snapshot = [impl_->delegate snapshot];
        return true;
    }
}

bool PhoneSensors::last_location(double& latitude, double& longitude) {
    @autoreleasepool {
        [impl_->delegate start];
        const link::PhoneSnapshot snapshot = [impl_->delegate snapshot];
        if (!snapshot.has_location) return false;
        latitude = snapshot.latitude;
        longitude = snapshot.longitude;
        return true;
    }
}

PhoneSensors::LastFix PhoneSensors::last_fix() {
    @autoreleasepool {
        [impl_->delegate start];
        const link::PhoneSnapshot snapshot = [impl_->delegate snapshot];
        LastFix fix;
        fix.has_position = snapshot.has_location;
        fix.lat = snapshot.latitude;
        fix.lon = snapshot.longitude;
        fix.heading_deg = snapshot.course_deg >= 0 ? snapshot.course_deg : 0.0f;
        // The session treats negative speed as 0 (the slow heartbeat).
        fix.speed_kmh = snapshot.speed_kmh >= 0 ? snapshot.speed_kmh : 0.0f;
        return fix;
    }
}

PhoneSensors& shared_phone_sensors() {
    static PhoneSensors sensors;
    return sensors;
}

}  // namespace agent::apple
#else  // !TARGET_OS_IOS: the macOS host check of the bridge; only the clock.

#import <Foundation/Foundation.h>

namespace agent::apple {

struct PhoneSensors::Impl {};

PhoneSensors::PhoneSensors() : impl_(std::make_unique<Impl>()) {}
PhoneSensors::~PhoneSensors() = default;

bool PhoneSensors::read(link::PhoneSnapshot& snapshot) {
    @autoreleasepool {
        snapshot = link::PhoneSnapshot{};
        NSDateFormatter* f = [[NSDateFormatter alloc] init];
        f.dateFormat = @"EEEE HH:mm";
        snapshot.local_time = [f stringFromDate:[NSDate date]].UTF8String ?: "";
        return true;
    }
}

bool PhoneSensors::last_location(double&, double&) { return false; }

PhoneSensors::LastFix PhoneSensors::last_fix() { return LastFix{}; }  // no fix on the host

PhoneSensors& shared_phone_sensors() {
    static PhoneSensors sensors;
    return sensors;
}

}  // namespace agent::apple
#endif
