// Link-time stand-in for the vehicle's libcurl.so.4. It is never installed or
// loaded: carplay-allplay only records the soname and these symbol names, and
// the vehicle supplies the real library at run time.
//
// The vehicle's libcurl has no symbol versions, so this file must not add any.
// When the receiver calls another curl function, add its name here. Otherwise
// the link fails with an undefined reference.
#define STUB(name) void name(void) {}

STUB(curl_easy_cleanup)
STUB(curl_easy_getinfo)
STUB(curl_easy_init)
STUB(curl_easy_pause)
STUB(curl_easy_reset)
STUB(curl_easy_setopt)
STUB(curl_slist_append)
STUB(curl_slist_free_all)
STUB(curl_free)
STUB(curl_global_init)
STUB(curl_multi_add_handle)
STUB(curl_multi_cleanup)
STUB(curl_multi_info_read)
STUB(curl_multi_init)
STUB(curl_multi_perform)
STUB(curl_multi_poll)
STUB(curl_multi_remove_handle)
STUB(curl_url)
STUB(curl_url_cleanup)
STUB(curl_url_get)
STUB(curl_url_set)
STUB(curl_version_info)
