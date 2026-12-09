#pragma once
#define ESP_GOTO_ON_FALSE(c,e,l,t,...) do { if (!(c)) { ret=(e); goto l; } } while(0)
#define ESP_RETURN_ON_FALSE(c,e,t,...) do { if (!(c)) return (e); } while(0)
