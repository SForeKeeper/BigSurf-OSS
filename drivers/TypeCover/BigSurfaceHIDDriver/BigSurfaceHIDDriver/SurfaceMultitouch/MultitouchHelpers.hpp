//
//  MultitouchHelpers.hpp
//  VoodooI2C
//
//  Created by Alexandre on 22/09/2017.
//  Copyright © 2017 Alexandre Daoud. All rights reserved.
//

#ifndef MultitouchHelpers_hpp
#define MultitouchHelpers_hpp

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>

typedef struct {
    UInt8 contact_count;
    OSArray* transducers;
    // Whole-pad force is not pressure independently measured at each finger.
    bool has_global_force = false;
    SInt32 global_force = 0;
    SInt32 global_force_max = 0;
    SInt32 global_force_min = 0;
    UInt32 force_click_threshold = 20;
} VoodooI2CMultitouchEvent;

typedef UInt32 MultitouchReturn;

#define MultitouchReturnContinue 0x0
#define MultitouchReturnBreak 0x1

#ifndef EXPORT
#define EXPORT __attribute__((visibility("default")))
#endif

#endif /* MultitouchHelpers_hpp */
