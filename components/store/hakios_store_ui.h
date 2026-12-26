/* hakios_store_ui.h -- shared by hakios_get.m (Get button, its state) and hakios_account.m (account sheet, sign-in) */
#import <UIKit/UIKit.h>

__attribute__((visibility("hidden"))) void hakios_say(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
__attribute__((visibility("hidden"))) id hakios_value(id object, NSString *key);
__attribute__((visibility("hidden"))) UIWindow *hakios_key_window(void);
__attribute__((visibility("hidden"))) UIViewController *hakios_top_controller(void);
/* the phone's language: Chinese, or English for everybody else */
__attribute__((visibility("hidden"))) NSString *hakios_text(NSString *english, NSString *chinese) NS_FORMAT_ARGUMENT(1);
__attribute__((visibility("hidden"))) void hakios_alert(NSString *title, NSString *message);
/* one request to installerd; LINE per answer line (its own thread), FINISHED(nil | why unreachable) on main */
__attribute__((visibility("hidden"))) void hakios_installer_talk(NSString *request, void (^line)(NSString *),
    void (^finished)(NSString *));

/* hakios_account.m; the sign-in page, and THEN (or nil) once the owner has signed in on it */
__attribute__((visibility("hidden"))) void hakios_account_install(void);
__attribute__((visibility("hidden"))) void hakios_account_present_signin(void (^then)(void));

/* hakios_key.m: the row for enrollment.snapshot on Apple's own account page */
__attribute__((visibility("hidden"))) void hakios_key_install(void);
