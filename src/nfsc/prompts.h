#ifndef NFSC_PROMPTS_H_
#define NFSC_PROMPTS_H_

namespace nfsc
{
namespace prompts
{

// Reads button_prompts (vita/pc, default vita), hide_cursor (default on) and ps2_layout (default off).
// Call once after pf::Config::load(), before the game runs.
void configure();

}
}

#endif
