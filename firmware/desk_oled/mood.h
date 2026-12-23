#pragma once
enum Mood { NEUTRAL, WIDE, FOCUS, HAPPY, SLEEPY, ASLEEP, SAD, TICKLE, ANGRY };
#include <Arduino.h>
struct Event { uint64_t ms; String state, text; };
