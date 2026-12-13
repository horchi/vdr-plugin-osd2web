/**
 *  osd2web plugin for the Video Disk Recorder
 *
 *  status.c
 *
 *  (c) 2017 Jörg Wendel
 *
 * This code is distributed under the terms and conditions of the
 * GNU GENERAL PUBLIC LICENSE. See the file COPYING for details.
 *
 **/

//***************************************************************************
// Includes
//***************************************************************************

#include <vdr/plugin.h>

#include "update.h"

#define FULLMATCH 1000

//***************************************************************************
// Matches
//***************************************************************************

eTimerMatch Matches(const cTimer* ti, const cEvent* event)
{
   if (event && ti->HasFlags(tfActive) && ti->Channel()->GetChannelID() == event->ChannelID())
   {
      int overlap = 0;
      bool useVps = ti->HasFlags(tfVps) && event->Vps();

      if (useVps)
         overlap = (ti->StartTime() == event->Vps()) ? FULLMATCH + (event->IsRunning() ? 200 : 100) : 0;

      if (!overlap)
      {
         if (ti->StartTime() <= event->StartTime() && event->EndTime() <= ti->StopTime())
            overlap = FULLMATCH;
         else if (ti->StopTime() <= event->StartTime() || event->EndTime() <= ti->StartTime())
            overlap = 0;
         else
            overlap = (std::min(ti->StopTime(), event->EndTime()) - std::max(ti->StartTime(), event->StartTime())) * FULLMATCH / std::max(event->Duration(), 1);
      }

      if (useVps)
         return overlap > FULLMATCH ? tmFull : tmNone;

      return overlap >= FULLMATCH ? tmFull : overlap > 0 ? tmPartial : tmNone;
   }

   return tmNone;
}

//***************************************************************************
// Timer Matches (by epg2vdr)
//***************************************************************************

void cTimerMatches::add(json_t* oEvent, const cEvent* event)
{
   if (oEvent && event && cPluginManager::GetPlugin("epg2vdr"))
      events.push_back({oEvent, event->EventID()});
}

void cTimerMatches::resolve()
{
   cPlugin* pEpg2Vdr = cPluginManager::GetPlugin("epg2vdr");

   for (const auto& e : events)
   {
      cTimer_Detail_V1 data;

      data.eventid = e.second;

      if (pEpg2Vdr && pEpg2Vdr->Service(EPG2VDR_TIMER_DETAIL_SERVICE, &data) && data.hastimer)
      {
         tell(3, "DEBUG: Timer match for event (%u) found", (unsigned int)e.second);
         addToJson(e.first, "timermatch", "full");
      }
   }

   events.clear();
}

//***************************************************************************
// Get Timer Match
//***************************************************************************

const cTimer* getTimerMatch(const cTimers* timers, const cEvent* event, eTimerMatch* match)
{
   cPlugin* pEpg2Vdr = cPluginManager::GetPlugin("epg2vdr");

   // with epg2vdr ... no database query here (the caller may hold VDR list locks),
   //   the caller resolves the match by cTimerMatches after releasing the locks

   if (pEpg2Vdr)
   {
      if (match)
         *match = tmNone;

      return 0;
   }

   // without ...

   const cTimer* t = 0;
   eTimerMatch m = tmNone;

   if (match)
      *match = m;

   if (!timers || !event)
      return 0;

   for (const cTimer* ti = timers->First(); ti; ti = timers->Next(ti))
   {
      eTimerMatch tm = Matches(ti, event);

      if (tm > m)
      {
         t = ti; m = tm;

         if (m == tmFull)
            break;
      }
   }

   if (match)
      *match = m;

   return t;
}
