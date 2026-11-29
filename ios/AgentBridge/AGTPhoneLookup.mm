#import "AGTPhoneLookup.h"

#import <Foundation/Foundation.h>
#import <TargetConditionals.h>

#include <sys/sysctl.h>

#include <atomic>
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
#import <Network/Network.h>
#import <UIKit/UIKit.h>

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

}  // namespace agent::apple
#endif

namespace agent::apple {

PhoneLookup& shared_phone_lookup() {
    static PhoneLookup lookup;
    return lookup;
}

}  // namespace agent::apple
