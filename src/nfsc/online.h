#ifndef NFSC_ONLINE_H_
#define NFSC_ONLINE_H_

namespace win32 { class WinApplication; }
namespace x86   { struct CPU; }

namespace nfsc { namespace online
{

// Starts the offline EA Nation virtual server & hooks (when config offline_online=on, default on).
void init(win32::WinApplication& app, const char* dataDirectory);
void shutdown();

// Called once per Present from framePresent() to maintain offline bot-mode state safely.
void onPresent(win32::WinApplication* app, x86::CPU& cpu);

}} // namespace nfsc::online

#endif
