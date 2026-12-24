/**
 *  osd2web plugin for the Video Disk Recorder
 *
 *  update.c
 *
 *  (c) 2017 Jörg Wendel
 *
 * This code is distributed under the terms and conditions of the
 * GNU GENERAL PUBLIC LICENSE. See the file COPYING for details.
 *
 **/

#include <sys/wait.h>
#include <signal.h>

#include <vdr/remote.h>
#include <vdr/plugin.h>

#include "update.h"
#include "config.h"

cUpdate* update {};

std::queue<std::string> cUpdate::messagesIn;
cMutex cUpdate::messagesInMutex;

std::map<int,cUpdate::CategoryConfig> cUpdate::menuMaxLines;
int cUpdate::menuCloseTrigger {no};

int cUpdate::updateDiaList {yes};

eMenuCategory cUpdate::menuCategory {mcUnknown};
int cUpdate::menuOpen {no};
std::string cUpdate::menuTitle {""};

pid_t cUpdate::browserPid {0};

//***************************************************************************
// OSD Service
//***************************************************************************

const char* cOsdService::events[] =
{
   "unknown",
   "takefocus",
   "leavefocus",
   "keypress",
   "channels",
   "maxlines",
   "login",
   "logout",
   "command",
   "epg",
   "switch",
   "output",

   0
};

const char* cOsdService::toName(Event event)
{
   if (event >= evUnknown && event < evCount)
      return events[event];

   return events[evUnknown];
}

cOsdService::Event cOsdService::toEvent(const char* name)
{
   for (int e = evUnknown; e < evCount; e++)
      if (strcasecmp(name, events[e]) == 0)
         return (Event)e;

   return evUnknown;
}

//***************************************************************************
// Class cUpdate
//***************************************************************************

cUpdate::cUpdate()
{
   browserPid = 0;
   triggerTimerUpdate = no;
   triggerRadioTextUpdate = no;
   triggerRecordingsUpdate = no;
   initialRecordingsUpdateAt = 0;
   triggerReplayUpdate = no;
   triggerReplayControlUpdate = no;
   triggerForce = no;
   nextPresentUpdateAt = time(0);
   epg2vdrIsLoaded = no;
   actualClientCount = 0;
   active = no;
   currentChannelNr = 0;
   haveActualEpg = no;
   activeControl = 0;
   activeControlFps = 1;
   activeReplayName = "";
   activeReplayFile = "";
   pingTime = 60;                      // timeout
   nextPing = time(0);
   fdInotify = na;
   wdInotify = 0;
   lastClientActionAt = time(0);
   attachedBySvdrp = no;
   cuttingMarks.isSet = no;
   viewMode = vmNormal;

   for (int i = 0; i <= mcCam; i++)
   {
      menuMaxLines[i].maxLines = 10;
      menuMaxLines[i].shape = osText;
   }

   config.confPath = strdup(cPlugin::ConfigDirectory("osd2web"));
   asprintf(&config.httpPath, "%s/http", config.confPath);

   if (!config.logoPath)
      asprintf(&config.logoPath, "%s/channellogos", config.confPath);

   if (!config.diaPath)
      asprintf(&config.diaPath, "%s/dia/", config.httpPath);

   webSock = new cWebSock(this, config.httpPath);
}

cUpdate::~cUpdate()
{
   delete webSock;
}

//***************************************************************************
// Push In Message (from WS to osd2web)
//***************************************************************************

int cUpdate::pushInMessage(const char* data)
{
   cMyMutexLock lock(&messagesInMutex);

   messagesIn.push(data);

   return success;
}

//***************************************************************************
// Push Message
//***************************************************************************

int cUpdate::pushOutMessage(json_t* oContents, const char* title, long client)
{
   json_t* obj = json_object();

   addToJson(obj, "event", title);
   json_object_set_new(obj, "object", oContents);

   char* p = json_dumps(obj, JSON_PRESERVE_ORDER);
   json_decref(obj);

   // remote control (FB) clients only need the actual channel/event, the channel group, the replay and the commands

   int toFbToo = strcmp(title, "actual") == 0 || strcmp(title, "commands") == 0 ||
      strcmp(title, "outputstate") == 0 || strcmp(title, "replay") == 0 ||
      strcmp(title, "replaycontrol") == 0 || strcmp(title, "channelgroup") == 0;

   webSock->pushOutMessage(p, (lws*)client, toFbToo);
   tell(4, "DEBUG: PushMessage [%s]", p);
   free(p);

   return done;
}

//***************************************************************************
// Is Editable Menu Category
//***************************************************************************

int cUpdate::isEditable(eMenuCategory category)
{
   return
      category >= mcPluginSetup &&
      category <= mcSetupMisc &&
      category != mcSetup;
}

//***************************************************************************
// Check Auto Attach (TV alive)
//***************************************************************************

int cUpdate::checkAutoAttach()
{
   static int lastTvState = na;
   static time_t nextAt = time(0);

   // if not already the default skin AND if iP configured
   //  => auto attach/detach is active!

   if (isDefaultSkin() || !config.tvIp || time(0) < nextAt)
      return done;

   int tvAlive = isAlive(config.tvIp);

   if (tvAlive == na)
   {
      tell(0, "Auto check of TV failed");
      nextAt = time(0) + 60;
      return fail;
   }

   if (tvAlive != lastTvState)
   {
      tell(1, "TV State change detected, TV is now '%s'", tvAlive ? "ON" : "OFF");
      setSkinAttachState(tvAlive ? no : yes, yes);
   }

   // check every 2 seconds

   nextAt = time(0) + 2;
   lastTvState = tvAlive;

   return done;
}

//***************************************************************************
// Set Skin Attach State
//***************************************************************************

int cUpdate::setSkinAttachState(int attach, int bySvdrp)
{
   if (isDefaultSkin())
   {
      tell(1, "Ignoring '%s' skin request, osd2web is configured as the default sikn",
           attach ? "attach" : "detach");
      return done;
   }

   if (!attach && attachedBySvdrp && !bySvdrp)
   {
      tell(1, "Ignoring 'detach' skin request, attach was performed by SVDRP");
      return done;
   }

   // attach ..

   if (attach && !isSkinAttached())
   {
      // restart the client OSD timeout, otherwise we get detached
      //   immediately if the last key action is older than clientOsdTimeout

      lastClientActionAt = time(0);
      Skins.SetCurrent(SKIN_NAME);
      tell(1, "Changed skin to '%s'", Skins.Current()->Name());
   }

   // detach ..

   else if (!attach && !isSkinAttached(Setup.OSDSkin))
   {
      Skins.SetCurrent(Setup.OSDSkin);
      cThemes::Load(Skins.Current()->Name(), Setup.OSDTheme, Skins.Current()->Theme());
      tell(1, "Changed skin to '%s'", Skins.Current()->Name());
   }

   if (bySvdrp)    // change only if attach is triggert by SVDRP!
      attachedBySvdrp = attach;

   updateSkinState();

   return done;
}

//***************************************************************************
// Toggle View
//***************************************************************************

int cUpdate::toggleView(int next)
{
   viewMode = viewMode == vmNormal ? vmDia : vmNormal;
   triggerForce = yes;

   tell(0, "View mode toggled to (%d)", viewMode);

   return done;
}

//***************************************************************************
// Set View
//***************************************************************************

int cUpdate::setView(ViewMode view)
{
   if (viewMode != view)
   {
      viewMode = view;
      triggerForce = yes;

      tell(0, "View mode set to (%d)", viewMode);
   }

   return done;
}

//***************************************************************************
// Stop
//***************************************************************************

void cUpdate::Stop()
{
   if (active)
   {
      active = no;
      Cancel(3);
   }
}

//***************************************************************************
// At Meanwhile
//***************************************************************************

void cUpdate::atMeanwhile()
{
   // dispatch pending triggers

   if (updateDiaList)
   {
      initDia(!isEmpty(config.diaPathCurrent) ? config.diaPathCurrent : config.diaPath);
      updateDiaList = no;
   }

   if (triggerForce)
   {
      forceRefresh();
   }
   else
   {
      updateDiaShow();

      if (checkFileService() > 0)
         updateCustomData();

      if (nextPresentUpdateAt <= time(0) || triggerRadioTextUpdate)
         updatePresentFollowing();

      if (triggerTimerUpdate)
         updateTimers();

      if (triggerRecordingsUpdate)
         updateRecordings();

      if (initialRecordingsUpdateAt && time(0) >= initialRecordingsUpdateAt)
      {
         initialRecordingsUpdateAt = 0;
         updateRecordings();
      }

      if (triggerReplayUpdate)
         updateReplay();   // calls updateReplayControl()
      else
         updateReplayControl();

      updateOutputState();
   }

   if (menuCloseTrigger)
   {
      if (!isDefaultSkin() && isSkinAttached())
         setSkinAttachState(no);

      menuCloseTrigger = no;
   }

   if (!attachedBySvdrp && !isDefaultSkin() && isSkinAttached() &&
       lastClientActionAt < time(0) - config.clientOsdTimeout)
   {
      tell(0, "Info: Detaching from skin interface, no client key action"
           " since (%ld) seconds", time(0) - lastClientActionAt);
      setSkinAttachState(no);
   }

   if (!webSock->getClientCount())
   {
      // detach from Skin interface?

      if (!attachedBySvdrp && isSkinAttached() && !isDefaultSkin())
      {
         tell(0, "Info: No client connected, detaching from skin interface");
         setSkinAttachState(no);
      }
   }

   if (webSock->getClientCount() != actualClientCount)
   {
      // client count changed ...
      //    nothing yet
   }

   //

   if (webSock->getClientCount() && !isDefaultSkin())
      checkAutoAttach();

   actualClientCount = webSock->getClientCount();
}

//***************************************************************************
// Fork Script
//***************************************************************************

int cUpdate::forkScript(int& pid, const char* script, char* const arguments[])
{
   pid = 0;

   tell(0, "Starting '%s'", script);

   if ((pid = fork()) < 0)
   {
      tell(0, "Error: Fork failed with %s", strerror(errno));
      pid = 0;
      return -1;
   }

   if (pid > 0)
   {
      // parent process,
      //  ... work is done

      return success;
   }

   char* argv[30]; memset(argv, 0, sizeof(argv));
   int argc = 0;

   // child code

   argv[argc++] = strdup(script);

   for (int i = 0; arguments[i]; i++)
      argv[argc++] = strdup(arguments[i]);

   argv[argc] = 0;

   tell(1, "Starting '%s' with '%s'", script, notNull(argv[1]));

   execv(script, argv);

   tell(0, "Process '%s' ended unexpectedly, reason was '%s'",
        script, strerror(errno));

   for (int i = 0; i < argc; i++)
      free(argv[i]);

   ::exit(0);

   return done;
}

//***************************************************************************
// Start Browser
//***************************************************************************

int cUpdate::startBrowser(int byUser)
{
   int res = success;

   // start browser?

   if (config.startBrowser || byUser)
   {
      char* args[30]; memset(args, 0, sizeof(args));
      char* browserScript;

      asprintf(&browserScript, "%s/%s", config.confPath, "startBrowser.sh");
      asprintf(&args[0], "http://localhost:%d/skins", config.webPort);
      asprintf(&args[1], "%s", config.browserDisplay);
      args[2] = 0;

      if (fileExists(browserScript))
      {
         res = forkScript(browserPid, browserScript, args);

         if (res == success)
            tell(0, "Started browser on display '%s', PID is (%d)", config.browserDisplay, browserPid);
      }
      else
      {
         res = fail;
         tell(0, "Error: Can't start browser '%s' not found!", browserScript);
      }

      free(browserScript);

      for (int i = 0; args[i]; i++)
         free(args[i]);
   }

   return res;
}

//***************************************************************************
// Stop Browser
//***************************************************************************

int cUpdate::stopBrowser()
{
   if (!browserPid)
      return done;

   tell(0, "Try to terminate browser with with pid (%d)", browserPid);

   if (kill(browserPid, SIGTERM) < 0)
   {
      tell(0, "Error: Terminating browser with pid (%d) failed, error was '%s'",
           browserPid, strerror(errno));
      return fail;
   }

   // wait up to 5 secons for the browser to quit

   time_t timeoutAt = time(0) + 5;
   int status = 0;

   while (waitpid(browserPid, &status, WNOHANG) == 0)
   {
      usleep(10000);

      if (time(0) > timeoutAt)
      {
         browserPid = 0;
         tell(0, "Giving up, browser seems not to be terminating");
         return fail;
      }
   }

   tell(0, "Browser exited with %d", WEXITSTATUS(status));
   browserPid = 0;

   return success;
}

//***************************************************************************
// Action
//***************************************************************************

void cUpdate::Action()
{
   int state;

   tell(0, "osd2web plugin thread started (pid=%d)", getpid());

   initialRecordingsUpdateAt = time(0) + 30;

   // init File Service

   initFileService();

   // init web socket

   while ((state = webSock->init(config.webPort, pingTime, "", false)) != success)
   {
      tell(0, "Retrying in 2 seconds");
      sleep(2);
   }

   if (state != success)
   {
      tell(0, "osd2web plugin thread aborted (pid=%d)!", getpid());
      return ;
   }

   active = yes;

   // start browser

   if (active)
      startBrowser();

   // main loop

   while (active)
   {
      atMeanwhile();

      // data from clients

      dispatchClientRequest();
      usleep(5000);

      // webSock->performData(cWebSock::mtData);       // data to client(s)
   }

   stopBrowser();

   active = no;
   tell(0, "osd2web plugin thread ended (pid=%d)", getpid());
}

//***************************************************************************
// Dispatch Client Data
//***************************************************************************

int cUpdate::dispatchClientRequest()
{
   int status = fail;
   json_error_t error;
   json_t *oData, *oObject;
   Event event = evUnknown;

   cMutexLock lock(&messagesInMutex);

   // #TODO loop here while (!messagesIn.empty()) ?

   if (messagesIn.empty())
      return done;

   // { "event" : "keypress", "object" : { "key" : "menu", "repeat" : 1 } }

   tell(2, "DEBUG: Got '%s'", messagesIn.front().c_str());
   oData = json_loads(messagesIn.front().c_str(), 0, &error);

   // get the request

   event = cOsdService::toEvent(getStringFromJson(oData, "event", "<null>"));
   oObject = json_object_get(oData, "object");

   // dispatch client request

   switch (event)
   {
      case evTakeFocus:  status = performFocusRequest(oObject, yes);  break;
      case evLeaveFocus: status = performFocusRequest(oObject, no);   break;
      case evKeyPress:   status = performKeyPressRequest(oObject);    break;
      case evChannels:   status = performChannelsRequest(oObject);    break;
      case evMaxLines:   status = performMaxLineRequest(oObject);     break;
      case evCommand:    status = performCommand(oObject);            break;
      case evLogin:      status = performLogin(oObject);              break;
      case evEpg:        status = performEpgRequest(oObject);         break;
      case evSwitch:     status = performSwitchRequest(oObject);      break;
      case evOutput:     status = performOutputRequest(oObject);      break;

      default:
         tell(0, "Error: Received unexpected client request '%s' at [%s]",
              toName(event), messagesIn.front().c_str());
   }

   json_decref(oData);      // free the json object
   messagesIn.pop();

   return status;
}

//***************************************************************************
// Force Refresh
//***************************************************************************

void cUpdate::forceRefresh()
{
   updateDiaShow(yes);
   updateReplay(yes);

   nextPresentUpdateAt = time(0);
   updatePresentFollowing();       // trigger update of present/following

   updateCustomData();
   updateTimers();
   updateRecordings();
   updateCommands();

   if (menuCategory > mcUnknown)
      updateMenu();

   triggerForce = no;
}

//***************************************************************************
// Update Commands
//***************************************************************************

void cUpdate::updateCommands()
{
   json_t* oCommands {};
   commands2Json(oCommands);
   pushOutMessage(oCommands, "commands");
}

//***************************************************************************
// Perform Login
//***************************************************************************

int cUpdate::performLogin(json_t* oObject)
{
   int type = getIntFromJson(oObject, "type");
   long client = getLongFromJson(oObject, "client");
   long lastClient = getLongFromJson(oObject, "lastclient");

   // passive for 'old' client ...

   if (type == ctInteractive && lastClient)
   {
      json_t* oRole = json_object();
      addToJson(oRole, "role", "passive");
      addToJson(oRole, "havelogos", folderExists(config.logoPath));
      pushOutMessage(oRole, "rolechange", lastClient);
   }

   // and for 'new' client ...

   {
      json_t* oRole = json_object();
      addToJson(oRole, "role", type == ctInteractive ? "active" : "passive");
      addToJson(oRole, "havelogos", folderExists(config.logoPath));
      pushOutMessage(oRole, "rolechange", client);
   }

   if (type != ctFB)
   {
      updateSkinState();
      forceRefresh();
   }
   else
   {
      updatePresentFollowing();
      updateReplay(yes, client);
      updateCommands();
   }

   updateOutputState(yes);

   return done;
}

//***************************************************************************
// Perform Focus Request
//***************************************************************************

int cUpdate::performFocusRequest(json_t* oRequest, int focus)
{
   // leave: the menu shown by osd2web stays open (invisible at the TV) after the detach
   //   or if osd2web is the default skin -> close it

   if (!focus && menuOpen && isSkinAttached() && !attachedBySvdrp)
      cRemote::Put(kMenu);

   int status = setSkinAttachState(focus);

   // take with "menu" : 1 -> open the main menu, an already open one is closed and opened again
   //   since the items are sent only while drawing the menu (the requesting client missed them)

   if (focus && getIntFromJson(oRequest, "menu"))
   {
      lastClientActionAt = time(0);

      if (menuOpen)
         cRemote::Put(kMenu);

      cRemote::Put(kMenu);
   }

   return status;
}

//***************************************************************************
// Perform Key Press Request
//***************************************************************************

int cUpdate::performKeyPressRequest(json_t* oRequest)
{
   if (!oRequest)
      return fail;

   const char* keyName = getStringFromJson(oRequest, "key", "<null>");
   int repeat = getIntFromJson(oRequest, "repeat");
   int focus = getIntFromJson(oRequest, "focus", yes);  // "focus" : 0 -> don't attach skin on menu key
   eKeys key = cKey::FromString(keyName);

   lastClientActionAt = time(0);

   if (key == kNone)
   {
      tell(1, "Info: Received unknown key '%s'", keyName);
      return fail;
   }

   // auto attach on menu key

   if (!isDefaultSkin() && !isSkinAttached() && key == kMenu && focus)
      setSkinAttachState(yes);

   // process key press

   for (int i = 0; i < repeat; i++)
   {
      tell(3, "DEBUG: Put key (%d) '%s'", key, keyName);

      if (!cRemote::Put(key))
         tell(0, "Info: Sending key '%s' failed", keyName);
   }

   return success;
}

//***************************************************************************
// Perform Channels Request
//***************************************************************************

int cUpdate::performChannelsRequest(json_t* oRequest)
{
   json_t* oChannels = json_array();

   if (channels2Json(oChannels) == success)
      pushOutMessage(oChannels, "channels");

   return done;
}

//***************************************************************************
// Perform EPG Request
//***************************************************************************

int cUpdate::performEpgRequest(json_t* oRequest)
{
   // what's on now (present event of all channels):
   //   { "event" : "epg", "object" : { "mode" : "now" } }
   //   -> { "event" : "epg", "object" : { "mode" : "now", "events" : [ { <event incl. "channel">, ... } ] } }
   //
   // schedule of one channel (from the present event on, default is the current channel):
   //   { "event" : "epg", "object" : { "mode" : "schedule", "channelid" : "S19.2E-1-1019-10301", "count" : 30 } }
   //   -> { "event" : "epg", "object" : { "mode" : "schedule", "channel" : { ... }, "events" : [ { <event>, ... } ] } }

   const char* mode = getStringFromJson(oRequest, "mode", "now");
   const char* channelId = getStringFromJson(oRequest, "channelid", "");
   int count = getIntFromJson(oRequest, "count", 0);
   long client = getLongFromJson(oRequest, "client");
   int scheduleMode = strcmp(mode, "schedule") == 0;

   if (!scheduleMode && strcmp(mode, "now") != 0)
   {
      tell(0, "Error: Unexpected epg mode '%s'", mode);
      return fail;
   }

   json_t* oResult = json_object();
   json_t* oEvents = json_array();
   addToJson(oResult, "mode", scheduleMode ? "schedule" : "now");

   cTimerMatches timerMatches;        // resolved after the locks are released

   {
      GET_TIMERS_READ(timers);
      GET_CHANNELS_READ(channels);
      GET_SCHEDULES_READ(schedules);

      auto addEvent = [&](const cEvent* event, const cChannel* channel)
      {
         eTimerMatch timerMatch;
         json_t* oEvent = json_object();

         getTimerMatch(timers, event, &timerMatch);
         event2Json(oEvent, event, channel, timerMatch, no, cOsdService::osSmall);
         timerMatches.add(oEvent, event);
         json_object_del(oEvent, "components");    // not needed for lists
         json_array_append_new(oEvents, oEvent);
      };

      if (scheduleMode)
      {
         const cChannel* channel = !isEmpty(channelId)
            ? channels->GetByChannelID(tChannelID::FromString(channelId))
            : channels->GetByNumber(currentChannelNr);

         if (!channel)
         {
            tell(0, "Error: Can't get channel '%s' for epg request", channelId);
            json_decref(oEvents);
            json_decref(oResult);
            return fail;
         }

         json_t* oChannel = json_object();
         channel2Json(oChannel, channel);
         json_object_set_new(oResult, "channel", oChannel);

         const cSchedule* schedule = schedules ? schedules->GetSchedule(channel) : 0;

         if (schedule)
         {
            const cEvent* event = schedule->GetPresentEvent();

            if (!event)                        // no present event, start with the next one
            {
               time_t now = time(0);

               for (event = schedule->Events()->First(); event && event->EndTime() <= now; )
                  event = schedule->Events()->Next(event);
            }

            for (int n = 0; event && (!count || n < count); event = schedule->Events()->Next(event), n++)
               addEvent(event, 0);
         }
      }
      else
      {
         int n = 0;

         for (const cChannel* channel = channels->First(); channel && (!count || n < count); channel = channels->Next(channel))
         {
            if (channel->GroupSep())
               continue;

            const cSchedule* schedule = schedules ? schedules->GetSchedule(channel) : 0;
            const cEvent* present = schedule ? schedule->GetPresentEvent() : 0;

            if (present)
            {
               addEvent(present, channel);
               n++;
            }
         }
      }
   }

   timerMatches.resolve();

   json_object_set_new(oResult, "events", oEvents);
   pushOutMessage(oResult, "epg", client);

   return done;
}

//***************************************************************************
// Perform Switch Request
//***************************************************************************

int cUpdate::performSwitchRequest(json_t* oRequest)
{
   // { "event" : "switch", "object" : { "channelid" : "S19.2E-1-1019-10301" } }

   const char* channelId = getStringFromJson(oRequest, "channelid", "");

   lastClientActionAt = time(0);

   GET_CHANNELS_READ(channels);
   const cChannel* channel = channels->GetByChannelID(tChannelID::FromString(channelId));

   if (!channel)
   {
      tell(0, "Error: Can't switch to unknown channel '%s'", channelId);
      return fail;
   }

   tell(1, "Switch to channel (%d) '%s'", channel->Number(), channel->Name());

   if (!cDevice::PrimaryDevice()->SwitchChannel(channel, true))
   {
      tell(0, "Error: Switching to channel '%s' failed", channel->Name());
      return fail;
   }

   return success;
}

//***************************************************************************
// Output Plugin (attach / detach of the video output)
//   To avoid using a plugin only because it knows SVDRP commands with these
//   names, a plugin is used only if
//    - its name is one of the known output plugins (softhddevice and its forks)
//    - it offers the SVDRP commands STAT, ATTA and DETA
//    - STAT answers with the reply code (909-912) and text of the softhddevice
//      protocol ("SuspendMode is ...")
//***************************************************************************

const char* cUpdate::outputPluginNames[] =
{
   "softhddevice",
   "softhdcuvid",
   "softhdvaapi",
   "softhddrm",
   "softhdodroid",

   nullptr
};

// the command is expected at the begin of a not indented line of a help page,
//   not only at the begin of the page since some plugins (e.g. softhdodroid) miss
//   commas in their help array and the compiler joins several pages to one

int cUpdate::hasSvdrpCommand(cPlugin* plugin, const char* command)
{
   const char** pages = plugin->SVDRPHelpPages();
   size_t len = strlen(command);

   for (int i = 0; pages && pages[i]; i++)
   {
      for (const char* line = pages[i]; line; line = strchr(line, '\n'))
      {
         if (*line == '\n')
            line++;

         if (strncasecmp(line, command, len) == 0 &&
             (line[len] == ' ' || line[len] == '\n' || line[len] == '\t' || line[len] == '\0'))
            return yes;
      }
   }

   return no;
}

//***************************************************************************
// Query Output State
//   returns the STAT reply code (osExternal .. osDetached) or na
//***************************************************************************

int cUpdate::queryOutputState(cPlugin* plugin)
{
   int code = 900;
   cString reply = plugin->SVDRPCommand("STAT", "", code);

   if (code < osExternal || code > osDetached || !startswith(*reply, "SuspendMode is "))
      return na;

   return code;
}

const char* cUpdate::toOutputStateName(int state)
{
   switch (state)
   {
      case osExternal:  return "external";
      case osAttached:  return "attached";
      case osSuspended: return "suspended";
      case osDetached:  return "detached";
   }

   return "unknown";
}

void cUpdate::detectOutputPlugin()
{
   outputDetected = yes;

   for (int i = 0; cPlugin* plugin = cPluginManager::GetPlugin(i); i++)
   {
      int known = no;

      for (int n = 0; outputPluginNames[n]; n++)
         if (strcmp(plugin->Name(), outputPluginNames[n]) == 0)
            known = yes;

      if (!known)
         continue;

      if (!hasSvdrpCommand(plugin, "STAT") || !hasSvdrpCommand(plugin, "ATTA") || !hasSvdrpCommand(plugin, "DETA"))
      {
         tell(0, "Info: Output plugin '%s' ignored, it lacks the SVDRP commands STAT, ATTA or DETA", plugin->Name());
         continue;
      }

      if (queryOutputState(plugin) == na)
      {
         tell(0, "Info: Output plugin '%s' ignored, unexpected reply to STAT", plugin->Name());
         continue;
      }

      tell(0, "Info: Using output plugin '%s' for attach/detach", plugin->Name());
      outputPlugin = plugin;
      return;
   }
}

//***************************************************************************
// Update Output State
//   polled since the state is changed also by SVDRP or the OSD of the plugin
//***************************************************************************

void cUpdate::updateOutputState(int force)
{
   if (!force && (time(0) < nextOutputCheckAt || !webSock->getClientCount()))
      return;

   nextOutputCheckAt = time(0) + 3;

   if (!outputDetected)
      detectOutputPlugin();

   int state = outputPlugin ? queryOutputState(outputPlugin) : na;

   if (!force && state == outputState)
      return;

   outputState = state;

   json_t* obj = json_object();
   addToJson(obj, "available", state != na);

   if (state != na)
   {
      addToJson(obj, "plugin", outputPlugin->Name());
      addToJson(obj, "state", toOutputStateName(state));
   }

   pushOutMessage(obj, "outputstate");
}

//***************************************************************************
// Perform Output Request
//***************************************************************************

int cUpdate::performOutputRequest(json_t* oRequest)
{
   // { "event" : "output", "object" : { "action" : "toggle" } }   - toggle, attach or detach

   const char* action = getStringFromJson(oRequest, "action", "toggle");

   if (!outputPlugin)
   {
      tell(0, "Error: Output request '%s' ignored, no output plugin with attach/detach found", action);
      return fail;
   }

   int state = queryOutputState(outputPlugin);
   int attach = no;

   if (strcmp(action, "attach") == 0)
      attach = yes;
   else if (strcmp(action, "detach") == 0)
      attach = no;
   else if (strcmp(action, "toggle") == 0)
      attach = state != osAttached;
   else
   {
      tell(0, "Error: Unexpected output request '%s'", action);
      return fail;
   }

   const char* command = nullptr;

   if (attach && state == osDetached)
      command = "ATTA";
   else if (attach && state == osSuspended)
      command = "RESU";
   else if (!attach && state == osAttached)
      command = "DETA";

   if (command)
   {
      int code = 900;
      cString reply = outputPlugin->SVDRPCommand(command, "", code);
      tell(0, "Output plugin '%s': %s -> %s", outputPlugin->Name(), command, *reply);
   }

   updateOutputState(yes);

   return done;
}

//***************************************************************************
// Perform MaxLine Request
//***************************************************************************

int cUpdate::performMaxLineRequest(json_t* oRequest)
{
   // client set maxlines for the menu categories

   // { "event" : "maxlines", "object" : { "categories" : [ { "category" : "0", "maxlines" : "12", "shape" : "1" },
   //                                                       { "category" : "1", "maxlines" : "10", "shape" : "1" },
   //                                                       { "category" : "2", "maxlines" : "20", "shape" : "1" },
   //                                                     ] } }

   json_t* objMaxLines = json_object_get(oRequest, "categories");

   if (!objMaxLines || !json_is_array(objMaxLines))
      return fail;

   int count = json_array_size(objMaxLines);

   for (int i = 0; i < count; ++i)
   {
      json_t* obj = json_array_get(objMaxLines, i);
      int category = getIntFromJson(obj, "category");

      if (category >= 0 && category <= mcCam)
      {
         menuMaxLines[category].maxLines = getIntFromJson(obj, "maxlines");
         menuMaxLines[category].shape = (ObjectShape)getIntFromJson(obj, "shape");

         /* tell(2, "maxlines for category (%d) now (%d)", */
         /*      category, menuMaxLines[category].maxLines); */
      }
   }

   return done;
}

//***************************************************************************
// Perform Command
//***************************************************************************

int cUpdate::performCommand(json_t* oRequest)
{
   const char* command = getStringFromJson(oRequest, "command");
   long client = getLongFromJson(oRequest, "client");

   if (isEmpty(command))
      return fail;

   tell(0, "Perform command [%s]", command);

   int res;

   if ((res = system(command)) != 0)
   {
      if (res == -1)
         tell(0, "Error: Command '%s' failed, can't fork process, result was (%s)", command, strerror(errno));
      else
         tell(0, "Error: Result of command '%s' was (%d)", command, res);
   }

   // feedback to the requesting remote control (FB)

   if (client)
   {
      json_t* oResult = json_object();
      addToJson(oResult, "key", getStringFromJson(oRequest, "key", ""));
      addToJson(oResult, "success", (long)(res == 0));
      addToJson(oResult, "result", (long)(res == -1 ? -1 : WIFEXITED(res) ? WEXITSTATUS(res) : res));
      pushOutMessage(oResult, "commandresult", client);
   }

   return done;
}

//***************************************************************************
// Update Dia Show
//***************************************************************************

void cUpdate::updateDiaShow(int force)
{
   static time_t nextAt = time(0);

   if (viewMode != vmDia)
   {
      if (force)
      {
         json_t* oDiaShow = json_object();
         addToJson(oDiaShow, "active", no);
         pushOutMessage(oDiaShow, "diashow");
      }

      return;
   }

   if (time(0) < nextAt && !force)
      return;

   ImageFile* file;

   nextAt = time(0) + config.diaCycleTime;

   if (getNextDia(itCurrentDiaImage, file) != success)
   {
      tell(0, "Info: No next image for diashow found!");
      return;
   }

   json_t* oDiaShow = json_object();

   const char* start = file->path.c_str() + strlen(config.diaPath);

   while (*start && *start == '/')
      start++;

   std::string title = strReplace("/", " - ", start);

   addToJson(oDiaShow, "active", yes);
   addToJson(oDiaShow, "title", title.c_str());
   addToJson(oDiaShow, "filename", file->path.c_str() + strlen(config.httpPath));
   addToJson(oDiaShow, "width", file->width);
   addToJson(oDiaShow, "height", file->height);
   addToJson(oDiaShow, "orientation", file->orientation);
   addToJson(oDiaShow, "landscape", file->landscape);

   tell(0, "Update diashow image to '%s'", file->path.c_str());
   pushOutMessage(oDiaShow, "diashow");
}
