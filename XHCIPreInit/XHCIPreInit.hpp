//
//  XHCIPreInit.hpp
//  XHCIPreInit
//
//  Puts the AMD Renoir/Cezanne xHCI controllers (1022:1639, XHC0/XHC1)
//  into a clean state just before Apple's AppleUSBXHCIPCI attaches,
//  then steps aside. Idea taken from GUX-RyzenXHCIFix, where a short
//  GenericUSBXHCI start that exits early avoids the random boot hang.
//

#ifndef XHCIPreInit_hpp
#define XHCIPreInit_hpp

#include <IOKit/IOService.h>

class XHCIPreInit : public IOService {
    OSDeclareDefaultStructors(XHCIPreInit)

public:
    // Does all the work and always returns nullptr, so the next matching
    // driver (AppleUSBXHCIPCI) attaches to the controller as usual.
    IOService *probe(IOService *provider, SInt32 *score) override;
};

#endif /* XHCIPreInit_hpp */
