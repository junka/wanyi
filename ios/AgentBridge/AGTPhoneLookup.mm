#import "AGTPhoneLookup.h"

#import <Foundation/Foundation.h>
#import <TargetConditionals.h>

#include <sys/sysctl.h>

#include <atomic>
#include <utility>
#include <string>

namespace {

std::string utf8(NSString* s) { return s != nil ? std::string(s.UTF8String ?: "") : std::string(); }

std::string machine_model() {
    char machine[64] = {};
    std::size_t size = sizeof(machine) - 1;
    if (sysctlbyname("hw.machine", machine, &size, nullptr, 0) != 0) return {};
    return machine;
}

std::string thermal_zh(NSProcessInfoThermalState t) {
    switch (t) {
        case NSProcessInfoThermalStateNominal: return "正常";
        case NSProcessInfoThermalStateFair: return "略热";
        case NSProcessInfoThermalStateSerious: return "偏热";
        case NSProcessInfoThermalStateCritical: return "过热";
    }
    return {};
}

}  // namespace

#if TARGET_OS_IOS
#import <Contacts/Contacts.h>
#import <EventKit/EventKit.h>
#import <HealthKit/HealthKit.h>
#import <MapKit/MapKit.h>
#import <MediaPlayer/MediaPlayer.h>
#import <Network/Network.h>
#import <UIKit/UIKit.h>

#import "AGTPhoneSensors.h"

#include <algorithm>

namespace {

using agent::link::LookupAccess;

// "今天" / "明天" / "后天" / "周六 11/30".
NSString* day_label(NSDate* date) {
    NSCalendar* cal = [NSCalendar currentCalendar];
    NSDate* today = [cal startOfDayForDate:[NSDate date]];
    const NSInteger days = [cal components:NSCalendarUnitDay
                                  fromDate:today
                                    toDate:[cal startOfDayForDate:date]
                                   options:0]
                               .day;
    if (days == 0) return @"今天";
    if (days == 1) return @"明天";
    if (days == 2) return @"后天";
    if (days == -1) return @"昨天";
    NSDateFormatter* f = [[NSDateFormatter alloc] init];
    f.locale = [NSLocale localeWithLocaleIdentifier:@"zh_CN"];
    f.dateFormat = @"EEE M/d";
    return [f stringFromDate:date];
}

NSString* clock_text(NSDate* date) {
    NSDateFormatter* f = [[NSDateFormatter alloc] init];
    f.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
    f.dateFormat = @"HH:mm";
    return [f stringFromDate:date];
}

bool matches(NSString* haystack, NSString* needle) {
    return needle.length == 0 || (haystack != nil && [haystack localizedCaseInsensitiveContainsString:needle]);
}

// MKLocalSearch's point-of-interest category is an English identifier
// ("MKPOICategoryCafe"); a tool result the model reads is better in Chinese.
// Matched by string so a constant that does not exist on an older SDK is
// simply unknown rather than a compile error.
std::string poi_category_zh(NSString* category) {
    if (category == nil) return {};
    static const std::pair<const char*, const char*> kNames[] = {
        {"MKPOICategoryCafe", "咖啡店"},          {"MKPOICategoryRestaurant", "餐厅"},
        {"MKPOICategoryBakery", "面包店"},        {"MKPOICategoryFoodMarket", "超市"},
        {"MKPOICategoryPharmacy", "药店"},        {"MKPOICategoryHospital", "医院"},
        {"MKPOICategoryBank", "银行"},            {"MKPOICategoryATM", "取款机"},
        {"MKPOICategoryHotel", "酒店"},           {"MKPOICategoryGasStation", "加油站"},
        {"MKPOICategoryParking", "停车场"},       {"MKPOICategoryPublicTransport", "车站"},
        {"MKPOICategoryPark", "公园"},            {"MKPOICategoryMuseum", "博物馆"},
        {"MKPOICategoryStore", "商店"},           {"MKPOICategorySchool", "学校"},
        {"MKPOICategoryUniversity", "大学"},      {"MKPOICategoryFireStation", "消防站"},
        {"MKPOICategoryPolice", "派出所"},        {"MKPOICategoryPostOffice", "邮局"},
    };
    NSString* key = category;
    for (const auto& entry : kNames) {
        if ([key isEqualToString:[NSString stringWithUTF8String:entry.first]]) return entry.second;
    }
    return utf8(category);
}

}  // namespace

struct agent::apple::PhoneLookup::Impl {
    EKEventStore* events = [[EKEventStore alloc] init];
    CNContactStore* contacts = [[CNContactStore alloc] init];
    nw_path_monitor_t monitor = nullptr;
    std::atomic<int> network{-1};  // -1 unknown, 0 none, 1 Wi-Fi, 2 cellular, 3 wired, 4 other

    Impl() {
        monitor = nw_path_monitor_create();
        std::atomic<int>* out = &network;
        nw_path_monitor_set_update_handler(monitor, ^(nw_path_t path) {
            if (nw_path_get_status(path) != nw_path_status_satisfied) {
                out->store(0);
            } else if (nw_path_uses_interface_type(path, nw_interface_type_wifi)) {
                out->store(1);
            } else if (nw_path_uses_interface_type(path, nw_interface_type_cellular)) {
                out->store(2);
            } else if (nw_path_uses_interface_type(path, nw_interface_type_wired)) {
                out->store(3);
            } else {
                out->store(4);
            }
        });
        nw_path_monitor_set_queue(monitor, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
        nw_path_monitor_start(monitor);
        dispatch_async(dispatch_get_main_queue(), ^{
            [UIDevice currentDevice].batteryMonitoringEnabled = YES;
        });
    }
    ~Impl() {
        if (monitor != nullptr) nw_path_monitor_cancel(monitor);
    }

    // Full read access to events or reminders; asks once when undetermined.
    LookupAccess event_access(EKEntityType type) {
        switch ([EKEventStore authorizationStatusForEntityType:type]) {
            case EKAuthorizationStatusFullAccess: return LookupAccess::ok;
            case EKAuthorizationStatusNotDetermined:
                if (type == EKEntityTypeEvent) {
                    [events requestFullAccessToEventsWithCompletion:^(BOOL, NSError*){}];
                } else {
                    [events requestFullAccessToRemindersWithCompletion:^(BOOL, NSError*){}];
                }
                return LookupAccess::requested;
            default: return LookupAccess::denied;  // denied, restricted, write-only
        }
    }

    // HealthKit read access. iOS does not reveal whether read access was
    // granted (it would leak who has health data), so an empty query means
    // "no data or not allowed"; the caller reports what it found.
    HKHealthStore* health = [[HKHealthStore alloc] init];

    LookupAccess contact_access() {
        const CNAuthorizationStatus status = [CNContactStore authorizationStatusForEntityType:CNEntityTypeContacts];
        if (status == CNAuthorizationStatusAuthorized || static_cast<int>(status) == 4 /* limited, iOS 18 */) {
            return LookupAccess::ok;
        }
        if (status == CNAuthorizationStatusNotDetermined) {
            [contacts requestAccessForEntityType:CNEntityTypeContacts completionHandler:^(BOOL, NSError*){}];
            return LookupAccess::requested;
        }
        return LookupAccess::denied;
    }
};

namespace agent::apple {

PhoneLookup::PhoneLookup() : impl_(std::make_unique<Impl>()) {}
PhoneLookup::~PhoneLookup() = default;

link::LookupAccess PhoneLookup::events(int from_day, int days, bool upcoming, const std::string& text,
                                       std::vector<link::PhoneEvent>& out) {
    @autoreleasepool {
        out.clear();
        const LookupAccess access = impl_->event_access(EKEntityTypeEvent);
        if (access != LookupAccess::ok) return access;
        NSCalendar* cal = [NSCalendar currentCalendar];
        NSDate* today = [cal startOfDayForDate:[NSDate date]];
        NSDate* start = [cal dateByAddingUnit:NSCalendarUnitDay value:from_day toDate:today options:0];
        NSDate* end = [cal dateByAddingUnit:NSCalendarUnitDay value:std::max(1, days) toDate:start options:0];
        if (upcoming && [start compare:[NSDate date]] == NSOrderedAscending) start = [NSDate date];
        NSPredicate* predicate = [impl_->events predicateForEventsWithStartDate:start endDate:end calendars:nil];
        NSArray<EKEvent*>* found =
            [[impl_->events eventsMatchingPredicate:predicate] sortedArrayUsingSelector:@selector(compareStartDateWithEvent:)];
        NSString* needle = [NSString stringWithUTF8String:text.c_str()] ?: @"";
        for (EKEvent* e in found) {
            if (upcoming && [e.startDate compare:[NSDate date]] == NSOrderedAscending) continue;
            if (!matches(e.title, needle) && !matches(e.location, needle)) continue;
            link::PhoneEvent item;
            NSString* when = day_label(e.startDate);
            if (e.allDay) {
                when = [when stringByAppendingString:@" 全天"];
            } else if ([cal isDate:e.startDate inSameDayAsDate:e.endDate]) {
                when = [NSString stringWithFormat:@"%@ %@-%@", when, clock_text(e.startDate), clock_text(e.endDate)];
            } else {
                when = [NSString stringWithFormat:@"%@ %@", when, clock_text(e.startDate)];
            }
            item.when = utf8(when);
            item.title = utf8(e.title);
            // The first line of the location ("徐汇诊所\n上海市…" -> "徐汇诊所").
            item.location = utf8([e.location componentsSeparatedByString:@"\n"].firstObject);
            out.push_back(std::move(item));
            if (out.size() >= 20) break;
        }
        return LookupAccess::ok;
    }
}

link::LookupAccess PhoneLookup::reminders(const std::string& text, std::vector<link::PhoneReminder>& out) {
    @autoreleasepool {
        out.clear();
        const LookupAccess access = impl_->event_access(EKEntityTypeReminder);
        if (access != LookupAccess::ok) return access;
        NSPredicate* predicate = [impl_->events predicateForIncompleteRemindersWithDueDateStarting:nil
                                                                                           ending:nil
                                                                                        calendars:nil];
        __block NSArray<EKReminder*>* found = nil;
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        id fetch = [impl_->events fetchRemindersMatchingPredicate:predicate
                                                       completion:^(NSArray<EKReminder*>* reminders) {
                                                           found = reminders;
                                                           dispatch_semaphore_signal(done);
                                                       }];
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC)) != 0) {
            [impl_->events cancelFetchRequest:fetch];
            return LookupAccess::unavailable;
        }
        NSCalendar* cal = [NSCalendar currentCalendar];
        NSString* needle = [NSString stringWithUTF8String:text.c_str()] ?: @"";
        struct Item {
            NSDate* due;
            bool has_time;
            NSString* title;
        };
        std::vector<Item> items;
        for (EKReminder* r in found) {
            if (!matches(r.title, needle)) continue;
            NSDate* due = r.dueDateComponents != nil ? [cal dateFromComponents:r.dueDateComponents] : nil;
            const bool has_time = r.dueDateComponents != nil && r.dueDateComponents.hour != NSDateComponentUndefined;
            items.push_back({due, has_time, r.title ?: @""});
        }
        std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
            if (a.due == nil || b.due == nil) return a.due != nil && b.due == nil;
            return [a.due compare:b.due] == NSOrderedAscending;
        });
        for (const Item& i : items) {
            link::PhoneReminder item;
            item.title = utf8(i.title);
            if (i.due != nil) {
                NSString* due = day_label(i.due);
                if (i.has_time) due = [NSString stringWithFormat:@"%@ %@", due, clock_text(i.due)];
                item.due = utf8(due);
            }
            out.push_back(std::move(item));
            if (out.size() >= 20) break;
        }
        return LookupAccess::ok;
    }
}

link::LookupAccess PhoneLookup::contacts(const std::string& name, bool with_phone,
                                         std::vector<link::PhoneContact>& out) {
    @autoreleasepool {
        out.clear();
        const LookupAccess access = impl_->contact_access();
        if (access != LookupAccess::ok) return access;
        NSMutableArray<id<CNKeyDescriptor>>* keys = [NSMutableArray arrayWithObjects:
            [CNContactFormatter descriptorForRequiredKeysForStyle:CNContactFormatterStyleFullName],
            CNContactOrganizationNameKey, nil];
        if (with_phone) [keys addObject:CNContactPhoneNumbersKey];
        NSString* needle = [NSString stringWithUTF8String:name.c_str()] ?: @"";
        NSError* error = nil;
        NSArray<CNContact*>* found =
            [impl_->contacts unifiedContactsMatchingPredicate:[CNContact predicateForContactsMatchingName:needle]
                                                  keysToFetch:keys
                                                        error:&error];
        for (CNContact* c in found) {
            link::PhoneContact item;
            item.name = utf8([CNContactFormatter stringFromContact:c style:CNContactFormatterStyleFullName]);
            item.org = utf8(c.organizationName);
            if (with_phone && c.phoneNumbers.count > 0) item.phone = utf8(c.phoneNumbers.firstObject.value.stringValue);
            out.push_back(std::move(item));
            if (out.size() >= 5) break;
        }
        return LookupAccess::ok;
    }
}

link::LookupAccess PhoneLookup::device(link::PhoneDevice& out) {
    @autoreleasepool {
        out = link::PhoneDevice{};
        out.model = machine_model();
        out.os = "iOS " + utf8([UIDevice currentDevice].systemVersion);
        const float level = [UIDevice currentDevice].batteryLevel;
        out.battery_percent = level >= 0 ? static_cast<int>(level * 100 + 0.5f) : -1;
        const UIDeviceBatteryState state = [UIDevice currentDevice].batteryState;
        out.charging = state == UIDeviceBatteryStateCharging || state == UIDeviceBatteryStateFull;
        out.low_power = [NSProcessInfo processInfo].lowPowerModeEnabled;
        NSURL* home = [NSURL fileURLWithPath:NSHomeDirectory()];
        NSNumber* free = nil;
        if ([home getResourceValue:&free forKey:NSURLVolumeAvailableCapacityForImportantUsageKey error:nil] &&
            free != nil) {
            out.free_storage_gb = free.doubleValue / 1e9;
        }
        static const char* const kNetwork[] = {"无网络", "Wi-Fi", "蜂窝", "有线", "其他"};
        const int network = impl_->network.load();
        if (network >= 0 && network <= 4) out.network = kNetwork[network];
        out.thermal = thermal_zh([NSProcessInfo processInfo].thermalState);
        return LookupAccess::ok;
    }
}

link::LookupAccess PhoneLookup::music(link::PhoneMusic& out) {
    @autoreleasepool {
        out = link::PhoneMusic{};
        // The media remote's now-playing metadata is readable without any
        // permission; it carries titles, never audio.
        NSDictionary* info = [MPNowPlayingInfoCenter defaultCenter].nowPlayingInfo;
        if (info == nil || info[MPMediaItemPropertyTitle] == nil) return LookupAccess::ok;  // nothing playing
        out.title = utf8(info[MPMediaItemPropertyTitle]);
        out.artist = utf8(info[MPMediaItemPropertyArtist]);
        out.album = utf8(info[MPMediaItemPropertyAlbumTitle]);
        out.playing = [MPNowPlayingInfoCenter defaultCenter].playbackState !=
                      MPNowPlayingPlaybackStatePaused;
        return LookupAccess::ok;
    }
}

link::LookupAccess PhoneLookup::health(link::PhoneHealth& out) {
    @autoreleasepool {
        out = link::PhoneHealth{};
        HKHealthStore* store = impl_->health;
        if (![HKHealthStore isHealthDataAvailable]) return LookupAccess::unavailable;
        // Ask once for the read types the tool uses; iOS shows the read
        // sheet only the first time, and never reveals the outcome.
        NSSet<HKObjectType*>* read = [NSSet setWithObjects:
            [HKQuantityType quantityTypeForIdentifier:HKQuantityTypeIdentifierStepCount],
            [HKQuantityType quantityTypeForIdentifier:HKQuantityTypeIdentifierDistanceWalkingRunning],
            [HKQuantityType quantityTypeForIdentifier:HKQuantityTypeIdentifierHeartRate],
            [HKQuantityType quantityTypeForIdentifier:HKQuantityTypeIdentifierRestingHeartRate],
            [HKObjectType workoutType], nil];
        static std::atomic<bool> asked{false};
        if (!asked.exchange(true)) {
            [store requestAuthorizationToShareTypes:nil readTypes:read completion:^(BOOL, NSError*){}];
        }
        // iOS does not reveal read authorization (it would leak who has
        // health data), and authorizationStatusForType reports write access
        // only. So answer "ok" and let empty results mean "no data or not
        // allowed"; the formatter says "健康数据暂时没有可读的" in that case.

        NSCalendar* cal = [NSCalendar currentCalendar];
        NSDate* start = [cal startOfDayForDate:[NSDate date]];
        NSPredicate* today = [HKQuery predicateForSamplesWithStartDate:start endDate:[NSDate date]
                                                               options:HKQueryOptionStrictStartDate];
        // Bounded: each query waits at most ~1.2 s, the whole call under 2 s.
        const auto sum_today = [&](HKQuantityTypeIdentifier identifier, HKUnit* unit) -> double {
            HKQuantityType* type = [HKQuantityType quantityTypeForIdentifier:identifier];
            __block double value = -1;
            dispatch_semaphore_t done = dispatch_semaphore_create(0);
            HKStatisticsQuery* query = [[HKStatisticsQuery alloc]
                initWithQuantityType:type
                quantitySamplePredicate:today
                options:HKStatisticsOptionCumulativeSum
                completionHandler:^(HKStatisticsQuery*, HKStatistics* result, NSError*) {
                    if (result != nil) {
                        HKQuantity* sum = [result sumQuantity];
                        if (sum != nil) value = [sum doubleValueForUnit:unit];
                    }
                    dispatch_semaphore_signal(done);
                }];
            [store executeQuery:query];
            if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 1200 * NSEC_PER_MSEC)) != 0) {
                [store stopQuery:query];
                return -1;
            }
            return value;
        };
        const double steps = sum_today(HKQuantityTypeIdentifierStepCount, [HKUnit countUnit]);
        if (steps >= 0) out.steps_today = static_cast<int>(steps + 0.5);
        const double km = sum_today(HKQuantityTypeIdentifierDistanceWalkingRunning,
                                    [HKUnit meterUnitWithMetricPrefix:HKMetricPrefixKilo]);
        if (km >= 0) out.walking_distance_km = km;

        // The latest heart-rate sample.
        const auto latest = [&](HKQuantityTypeIdentifier identifier, HKUnit* unit) -> double {
            HKQuantityType* type = [HKQuantityType quantityTypeForIdentifier:identifier];
            __block double value = -1;
            dispatch_semaphore_t done = dispatch_semaphore_create(0);
            NSSortDescriptor* by_end = [NSSortDescriptor sortDescriptorWithKey:HKSampleSortIdentifierEndDate
                                                                     ascending:NO];
            HKSampleQuery* q = [[HKSampleQuery alloc]
                initWithSampleType:type
                predicate:nil
                limit:1
                sortDescriptors:@[ by_end ]
                resultsHandler:^(HKSampleQuery*, NSArray<HKSample*>* samples, NSError*) {
                    if (samples.count > 0) {
                        HKQuantitySample* s = (HKQuantitySample*)samples.firstObject;
                        value = [s.quantity doubleValueForUnit:unit];
                    }
                    dispatch_semaphore_signal(done);
                }];
            [store executeQuery:q];
            if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 1200 * NSEC_PER_MSEC)) != 0) {
                [store stopQuery:q];
                return -1;
            }
            return value;
        };
        HKUnit* bpm = [HKUnit unitFromString:@"count/min"];
        const double hr = latest(HKQuantityTypeIdentifierHeartRate, bpm);
        if (hr >= 0) out.heart_rate_bpm = static_cast<int>(hr + 0.5);
        const double resting = latest(HKQuantityTypeIdentifierRestingHeartRate, bpm);
        if (resting >= 0) out.resting_hr_bpm = static_cast<int>(resting + 0.5);

        // A workout still in progress.
        __block NSString* workout = nil;
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        NSPredicate* running = [HKQuery predicateForObjectsFromDate:[NSDate dateWithTimeIntervalSinceNow:-6 * 3600]
                                                                 toDate:[NSDate date]];
        HKSampleQuery* wq = [[HKSampleQuery alloc]
            initWithSampleType:[HKObjectType workoutType]
            predicate:running
            limit:1
            sortDescriptors:@[ [NSSortDescriptor sortDescriptorWithKey:HKSampleSortIdentifierEndDate ascending:NO] ]
            resultsHandler:^(HKSampleQuery*, NSArray<HKSample*>* samples, NSError*) {
                for (HKWorkout* w in samples) {
                    if (w.endDate != nil && [w.endDate compare:[NSDate dateWithTimeIntervalSinceNow:-120]] == NSOrderedAscending) {
                        continue;  // finished more than two minutes ago
                    }
                    NSString* kind = @"运动";
                    if (w.workoutActivityType == HKWorkoutActivityTypeRunning) kind = @"跑步";
                    else if (w.workoutActivityType == HKWorkoutActivityTypeCycling) kind = @"骑行";
                    else if (w.workoutActivityType == HKWorkoutActivityTypeWalking) kind = @"步行";
                    NSDateComponentsFormatter* f = [[NSDateComponentsFormatter alloc] init];
                    f.allowedUnits = NSCalendarUnitHour | NSCalendarUnitMinute;
                    f.unitsStyle = NSDateComponentsFormatterUnitsStyleAbbreviated;
                    NSString* duration = [f stringFromTimeInterval:[NSDate date].timeIntervalSinceDate:w.startDate] ?: @"";
                    workout = [NSString stringWithFormat:@"%@ %@", kind, duration];
                    break;
                }
                dispatch_semaphore_signal(done);
            }];
        [store executeQuery:wq];
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 1200 * NSEC_PER_MSEC)) == 0) {
            if (workout != nil) out.workout = utf8(workout);
        } else {
            [store stopQuery:wq];
        }
        out.available = true;
        return LookupAccess::ok;
    }
}

link::LookupAccess PhoneLookup::nearby(const std::string& text, std::size_t cap,
                                       std::vector<link::PhoneNearby>& out) {
    @autoreleasepool {
        out.clear();
        double latitude = 0, longitude = 0;
        // The fix the phone already has (the sensors read it, so this needs no
        // extra permission); no fix yet: nothing to search around.
        if (!shared_phone_sensors().last_location(latitude, longitude)) {
            return LookupAccess::unavailable;
        }
        CLLocation* here = [[CLLocation alloc] initWithLatitude:latitude longitude:longitude];
        NSString* needle = [NSString stringWithUTF8String:text.c_str()] ?: @"";
        // Objective-C names this MKLocalSearchRequest; the Swift nesting
        // (MKLocalSearch.Request) is the same class.
        MKLocalSearchRequest* request = [[MKLocalSearchRequest alloc] init];
        request.naturalLanguageQuery = needle.length > 0 ? needle : @"附近";
        request.region = MKCoordinateRegionMakeWithDistance(here.coordinate, 1200, 1200);
        __block NSArray<MKMapItem*>* found = nil;
        __block bool failed = false;
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        MKLocalSearch* search = [[MKLocalSearch alloc] initWithRequest:request];
        [search startWithCompletionHandler:^(MKLocalSearchResponse* response, NSError* error) {
            if (response != nil) found = response.mapItems;
            failed = error != nil;
            dispatch_semaphore_signal(done);
        }];
        // A tool call is synchronous: wait a bounded time, then give up.
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 1800 * NSEC_PER_MSEC)) != 0) {
            [search cancel];
            return LookupAccess::unavailable;
        }
        if (failed && found == nil) return LookupAccess::unavailable;
        const std::size_t limit = std::max<std::size_t>(1, cap / 24);  // a few fit a tool result
        for (MKMapItem* item in found) {
            link::PhoneNearby p;
            p.name = utf8(item.name);
            if (item.placemark.thoroughfare != nil && p.name.empty()) p.name = utf8(item.placemark.thoroughfare);
            p.category = poi_category_zh(item.pointOfInterestCategory);
            const double meters = [item.placemark.location distanceFromLocation:here];
            if (meters >= 0) p.distance_m = static_cast<int>(meters + 0.5);
            if (p.name.empty()) continue;
            out.push_back(std::move(p));
            if (out.size() >= limit) break;
        }
        return LookupAccess::ok;
    }
}

}  // namespace agent::apple

#else  // !TARGET_OS_IOS: the macOS host check of the bridge; only the device.

struct agent::apple::PhoneLookup::Impl {};

namespace agent::apple {

PhoneLookup::PhoneLookup() : impl_(std::make_unique<Impl>()) {}
PhoneLookup::~PhoneLookup() = default;

link::LookupAccess PhoneLookup::events(int, int, bool, const std::string&, std::vector<link::PhoneEvent>& out) {
    out.clear();
    return link::LookupAccess::unavailable;
}
link::LookupAccess PhoneLookup::reminders(const std::string&, std::vector<link::PhoneReminder>& out) {
    out.clear();
    return link::LookupAccess::unavailable;
}
link::LookupAccess PhoneLookup::contacts(const std::string&, bool, std::vector<link::PhoneContact>& out) {
    out.clear();
    return link::LookupAccess::unavailable;
}
link::LookupAccess PhoneLookup::device(link::PhoneDevice& out) {
    @autoreleasepool {
        out = link::PhoneDevice{};
        out.model = machine_model();
        out.os = utf8([NSProcessInfo processInfo].operatingSystemVersionString);
        out.low_power = [NSProcessInfo processInfo].lowPowerModeEnabled;
        out.thermal = thermal_zh([NSProcessInfo processInfo].thermalState);
        return link::LookupAccess::ok;
    }
}
link::LookupAccess PhoneLookup::music(link::PhoneMusic& out) {
    out = link::PhoneMusic{};
    return link::LookupAccess::unavailable;
}
link::LookupAccess PhoneLookup::health(link::PhoneHealth& out) {
    out = link::PhoneHealth{};
    return link::LookupAccess::unavailable;
}
link::LookupAccess PhoneLookup::nearby(const std::string&, std::size_t, std::vector<link::PhoneNearby>& out) {
    out.clear();
    return link::LookupAccess::unavailable;
}

}  // namespace agent::apple
#endif

namespace agent::apple {

PhoneLookup& shared_phone_lookup() {
    static PhoneLookup lookup;
    return lookup;
}

}  // namespace agent::apple
