//
//  RyzenXHCIBootFix.hpp
//  RyzenXHCIBootFix
//
//  Puts AMD APU xHCI controllers into a clean state just before Apple's
//  AppleUSBXHCIPCI attaches, then steps aside. Fixes random boot freezes
//  on AMD Ryzen APU systems. Not a USB driver.
//
//  Copyright (c) 2026 brkbrlz16. MIT License, see LICENSE.
//

#ifndef RyzenXHCIBootFix_hpp
#define RyzenXHCIBootFix_hpp

#include <IOKit/IOService.h>

class RyzenXHCIBootFix : public IOService {
    OSDeclareDefaultStructors(RyzenXHCIBootFix)

public:
    // Does all the work and always returns nullptr, so the next matching
    // driver (AppleUSBXHCIPCI) attaches to the controller as usual.
    IOService *probe(IOService *provider, SInt32 *score) override;
};

#endif /* RyzenXHCIBootFix_hpp */
