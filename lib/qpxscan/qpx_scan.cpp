/*
 * This file is part of the QPxTool project.
 * Copyright (C) 2007-2009, Gennady "ShultZ" Kozlov <qpxtool@mail.ru>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 * See the file "COPYING" for the exact licensing terms.
 *
 */

#include <stdio.h>
#include <stdlib.h>
#include <strings.h>

#include "qpx_scan.h"

#if defined(__unix) || defined(__unix__) || (defined(__APPLE__) && defined(__MACH__))
#include <dlfcn.h>
#elif defined(_WIN32) || defined(_WIN64)
// Removed include for <windows.h>, since it's already included via
// <qpx_scan.h> --> <qpx_mmc.h> --> <qpx_transport.h>
// The aliased functions below reside in:  <libloaderapi.h> in Win32 and mingw-w64, or
#define dlopen(n, f) LoadLibraryA(n) //  <winbase.h>      in legacy mingw32.
#define dlsym(l, n) GetProcAddress(l, n)
#define dlclose(l) FreeLibrary(l)

char serr[255];

char* dlerror() {
	int err = GetLastError();
	if (!err) return 0;
	sprintf(serr, "Library load error %d", err);
	return serr;
};

#endif

#include <sys/types.h>
#include <dirent.h>

#include <set>
#include <string>
#include <vector>

// #include <qpx_scan.h> // <-- moved above to avoid having to include <windows.h> twice
// #include <qpx_mmc.h> // <-- removed, already called in <qpx_scan.h>
#include <qpx_writer.h>
#include <plextor_features.h>

const char* FALLBACK_PLUGIN_NAME = "C2P"; // modernization

static std::vector<std::string> get_plugin_paths() {
	std::vector<std::string> raw;
#if defined(__unix) || defined(__unix__) || (defined(__APPLE__) && defined(__MACH__))
	const char* appdir = getenv("APPDIR");
	if (appdir && *appdir) {
		// When running from an AppImage, the APPDIR envvar is the AppDir root,
		// plugins are bundled under $APPDIR/usr/lib(64)/qpxtool.
		raw.push_back(std::string(appdir) + "/usr/lib/qpxtool");
		raw.push_back(std::string(appdir) + "/usr/lib64/qpxtool");
		return raw;
	}
#endif
	for (int i = 0; strlen(ppaths[i]); i++) raw.push_back(ppaths[i]);

	// Deduplicate entries that resolve to the same directory.
	std::vector<std::string> paths;
	std::set<std::string> seen;
	for (size_t i = 0; i < raw.size(); i++) {
		std::string key = raw[i];
#if !defined(_WIN32) && !defined(_WIN64)
		char* canon = realpath(raw[i].c_str(), NULL);
		if (canon) {
			key = canon;
			free(canon);
		}
#endif
		if (seen.insert(key).second) paths.push_back(raw[i]);
	}
	return paths;
}

qscanner::qscanner(drive_info* idev) {
	dev = idev;
	writer = NULL;
	plugin = NULL;
	pluginlib = NULL;
	plugin_create = NULL;
	plugin_destroy = NULL;
	attached = 0;
	listed = 0;
	speed = -1;
	lba_sta = 0;
	lba_end = -1;
	tchar = -1;
	lock_drive_enabled = true;
	drive_is_locked = false;
}

qscanner::~qscanner() {
	if (drive_is_locked) {
		unlock_drive(dev);
		drive_is_locked = false;
	}
	if (attached) plugin_detach();
}

void qscanner::setTestSpeed(int ispeed) { speed = ispeed; }

bool qscanner::setTestWrite(bool simul) {
	if (dev->media.type & DISC_DVDplus) {
		if (isPlextor(dev)) {
			if (isPlextorLockPresent(dev) || !plextor_px755_do_auth(dev)) {
				printf("Turning PLEXTOR DVD+R(W) TestWrite %s\n", simul ? "ON" : "OFF");
				WT_simul = 0;
				dev->plextor.testwrite_dvdplus = simul;
				return plextor_set_testwrite_dvdplus(dev);
			} else {
				printf("Found locked PLEXTOR drive. Can't handle DVD+R(W) TestWrite!\n");
				return 1;
			}
		} else {
			if (simul) {
				printf("TestWrite on DVD+R(W) supported on PLEXTOR drives only!\n");
				WT_simul = 0;
				return 1;
			} else {
				WT_simul = 0;
				return 0;
			}
		}
	} else {
		if ((dev->media.type & DISC_CD) && (dev->capabilities & CAP_TEST_WRITE_CD)) {
			printf("Turning TestWrite (CD) %s\n", simul ? "ON" : "OFF");
			WT_simul = simul;
			return 0;
		} else if ((dev->media.type & DISC_DVDminus) && (dev->capabilities & CAP_TEST_WRITE_DVD)) {
			printf("Turning TestWrite (DVD) %s\n", simul ? "ON" : "OFF");
			WT_simul = simul;
			return 0;
		} else {
			WT_simul = 0;
			if (simul) {
				if ((dev->media.type & DISC_DVDRAM)) {
					printf("DVD-RAM media doesn't support TestWrite!\n");
				} else {
					printf("Drive doesn't support TestWrite on this media!\n");
				}
				return 1;
			} else {
				return 0;
			}
		}
	}
}

void qscanner::stop() {
	stop_req = 1;
	if (writer) writer->stop();
};

void qscanner::stat() { stat_req = 1; };


int qscanner::run(char* test) {
	int r = -1;
	stop_req = 0;
	stat_req = 0;
	if (!dev->media.type) {
		printf("No media detected!\n");
		return 1;
	}
	if (!(dev->media.type & (DISC_CD | DISC_DVD | DISC_BD))) {
		printf("Unsupported media!\n");
		return 2;
	}

	if (lock_drive_enabled) {
		if (!dev->silent) printf("Locking drive for exclusive test access...\n");
		lock_drive(dev);
		drive_is_locked = true;
	}

	//	set_speed(dev,speed);
	if (!strcmp(test, "rt")) {
		if (lba_end < 0 || lba_end > dev->media.capacity) lba_end = dev->media.capacity - 1;
		r = run_rd_transfer();
	} else if (!strcmp(test, "wt")) {
		if (lba_end < 0 || lba_end > dev->media.capacity_total) lba_end = dev->media.capacity_total - 1;
		r = run_wr_transfer();
	} else if (!strcmp(test, "errc")) {
		if (lba_end < 0 || lba_end > dev->media.capacity) lba_end = dev->media.capacity - 1;
		if (dev->media.type & DISC_CD) {
			r = run_cd_errc();
		} else if (dev->media.type & DISC_DVD) {
			r = run_dvd_errc();
		} else if (dev->media.type & DISC_BD) {
			r = run_bd_errc();
		}
	} else if (!strcmp(test, "jb")) {
		if (lba_end < 0 || lba_end > dev->media.capacity) lba_end = dev->media.capacity - 1;
		if (dev->media.type & DISC_CD) {
			r = run_cd_jb();
		} else if (dev->media.type & DISC_DVD) {
			r = run_dvd_jb();
		}
	} else if (!strcmp(test, "ft")) {
		if (lba_end < 0 || lba_end > dev->media.capacity_total) lba_end = dev->media.capacity_total - 1;
		r = run_fete();
	} else if (!strcmp(test, "ta")) {
		if (dev->media.type & DISC_CD) {
			r = run_cd_ta();
		} else if (dev->media.type & DISC_DVD) {
			r = run_dvd_ta();
		}
	}

	if (drive_is_locked) {
		if (!dev->silent) printf("Unlocking drive...\n");
		unlock_drive(dev);
		drive_is_locked = false;
	}

	return r;
}

int qscanner::check_test(unsigned int test) {
	if (!attached) return -1;
	return plugin->check_test(test);
}

int qscanner::errc_data() {
	if (!attached) return -1;
	return plugin->errc_data();
}

int* qscanner::get_test_speeds(unsigned int test) {
	if (!attached) return NULL;
	return plugin->get_test_speeds(test);
}

int qscanner::plugins_probe(bool test, bool probe_enable) {
	char* pname;
	char* ppath;
	DIR* dir;
	struct dirent* dentry;
	int r = 1;
	std::vector<std::string> plugin_paths = get_plugin_paths();
	for (size_t i = 0; i < plugin_paths.size() && !attached; i++) {
		ppath = (char*)plugin_paths[i].c_str();
		if (!dev->silent) printf("Looking for plugins in %s...\n", ppath);
		dir = opendir(ppath);
		if (dir) {
			dentry = readdir(dir);
			while (dentry && !attached) {
				if (!strncmp(dentry->d_name, "libqscan_", 9)) {
					if (!dev->silent) printf("FOUND: %s\n", dentry->d_name);
					size_t pname_size = strlen(dentry->d_name) + strlen(ppath) + 2;
					pname = (char*)malloc(pname_size);
#if defined(_WIN32) || defined(_WIN64)
					snprintf(pname, pname_size, "%s\\%s", ppath, dentry->d_name);
#else
					snprintf(pname, pname_size, "%s/%s", ppath, dentry->d_name);
#endif
					plugin_attach(pname, probe_enable, 0, !test);
					if (attached) {
						r = 0;
						if (test) {
							plugin_detach();
						} else {
							if (!strcmp(plugin->name(), FALLBACK_PLUGIN_NAME)) {
								//	printf("Found fallback plugin, return...\n");
								plugin_detach();
								r = 1;
							}
						}
					}
					free(pname);
				}
				dentry = readdir(dir);
			}
			closedir(dir);
		}
	}
	return r;
}

int qscanner::plugins_probe_all(probe_result* results, int max_results) {
	char* pname;
	char* ppath;
	DIR* dir;
	struct dirent* dentry;
	int count = 0;
	bool was_silent = dev->silent;

	std::vector<std::string> plugin_paths = get_plugin_paths();
	for (size_t i = 0; i < plugin_paths.size() && count < max_results; i++) {
		ppath = (char*)plugin_paths[i].c_str();
		if (!dev->silent) printf("Looking for plugins in %s...\n", ppath);
		dir = opendir(ppath);
		if (dir) {
			dentry = readdir(dir);
			while (dentry && count < max_results) {
				if (!strncmp(dentry->d_name, "libqscan_", 9)) {
					size_t pname_size = strlen(dentry->d_name) + strlen(ppath) + 2;
					pname = (char*)malloc(pname_size);
#if defined(_WIN32) || defined(_WIN64)
					snprintf(pname, pname_size, "%s\\%s", ppath, dentry->d_name);
#else
					snprintf(pname, pname_size, "%s/%s", ppath, dentry->d_name);
#endif
					dev->silent = 1;
					plugin_attach(pname, true, 0, 1);
					dev->silent = was_silent;
					if (attached) {
						if (strcmp(plugin->name(), FALLBACK_PLUGIN_NAME)) {
							strncpy(results[count].name, plugin->name(), sizeof(results[count].name) - 1);
							results[count].name[sizeof(results[count].name) - 1] = '\0';
							strncpy(results[count].desc, plugin->desc(), sizeof(results[count].desc) - 1);
							results[count].desc[sizeof(results[count].desc) - 1] = '\0';
							results[count].chk_features = dev->chk_features;
							count++;
						}
						plugin_detach();
					}
					free(pname);
				}
				dentry = readdir(dir);
			}
			closedir(dir);
		}
	}
	// Sort results alphabetically by name (case-insensitive) for deterministic selection
	for (int a = 0; a < count - 1; a++)
		for (int b = a + 1; b < count; b++)
			if (strcasecmp(results[a].name, results[b].name) > 0) {
				probe_result tmp = results[a];
				results[a] = results[b];
				results[b] = tmp;
			}
	return count;
}

int qscanner::plugin_attach_fallback() { return plugin_attach(FALLBACK_PLUGIN_NAME); }

int qscanner::plugin_attach(const char* name) { // modernization
	char* pname;
	char* ppath;
	DIR* dir;
	struct dirent* dentry;
	int r = 1;
	if (attached || !name) return 2;

	std::vector<std::string> plugin_paths = get_plugin_paths();
	for (size_t i = 0; i < plugin_paths.size() && !attached; i++) {
		ppath = (char*)plugin_paths[i].c_str();
		if (!dev->silent) printf("Looking for plugins in %s...\n", ppath);
		dir = opendir(ppath);
		if (dir) {
			dentry = readdir(dir);
			while (dentry && !attached) {
				if (!strncmp(dentry->d_name, "libqscan_", 9)) {
					if (!dev->silent) printf("FOUND: %s\n", dentry->d_name);
					size_t pname_size = strlen(dentry->d_name) + strlen(ppath) + 2;
					pname = (char*)malloc(pname_size);
#if defined(_WIN32) || defined(_WIN64)
					snprintf(pname, pname_size, "%s\\%s", ppath, dentry->d_name);
#else
					snprintf(pname, pname_size, "%s/%s", ppath, dentry->d_name);
#endif
					plugin_attach(pname, 0, 1, 1);

					if (attached) {
						if (strcmp(plugin->name(), name))
							plugin_detach();
						else
							r = 0;
					}
					free(pname);
				}
				dentry = readdir(dir);
			}
			closedir(dir);
		}
	}
	if (!attached)
		printf("Can't find plugin '%s'\n", name);
	else if (!strcmp(plugin->name(), FALLBACK_PLUGIN_NAME)) {
		printf("Fallback plugin loaded: '%s'\n", name);
	} else {
		printf("Forced plugin loaded: '%s'\n", name);
	}
	return r;
}

int qscanner::plugin_attach(char* pname, bool probe_enable, bool no_detach, bool silent) {
	bool blacklisted = 0;
	drivedesc* devlist;
	if (attached) return 2;
	listed = 0;

	//	pluginlib = dlopen( pname, RTLD_NOW | RTLD_GLOBAL);
	pluginlib = dlopen(pname, RTLD_LAZY | RTLD_GLOBAL);
	if (!pluginlib) {
		printf("0 dlopen err: %s\n", dlerror());
		//		printf("can't open library!\n");
		goto plugin_attach_liberr;
	}
//	if (!dev->silent) printf("pluginlib = %p\n", pluginlib);
#if !defined(_WIN32) && !defined(_WIN64)
	if (dlerror()) {
		printf("1 dlopen err: %s\n", dlerror());
		goto plugin_attach_err;
	}
#endif
	if (!dev->silent) printf("plugin lib opened: %s\n", pname);
	plugin_create = (scan_plugin * (*)(drive_info*)) dlsym(pluginlib, "plugin_create");
#if !defined(_WIN32) && !defined(_WIN64)
	if (dlerror()) {
#else
	if (!plugin_create) {
#endif
		printf("error searching symbol \"plugin_create\" : %s\n", dlerror());
		goto plugin_attach_err;
	}
	//	printf("symbol \"plugin_create\" found!\n");
	//*(void **) (&plugin_destroy) = dlsym(pluginlib, "plugin_destroy");
	plugin_destroy = (void (*)(scan_plugin*))dlsym(pluginlib, "plugin_destroy");
#if !defined(_WIN32) && !defined(_WIN64)
	if (dlerror()) {
#else
	if (!plugin_destroy) {
#endif
		printf("error searching symbol \"plugin_destroy\" : %s\n", dlerror());
		goto plugin_attach_err;
	}
	//	printf("symbol \"plugin_destroy\" found!\n");
	/*
	slist = (drivedesc*) dlsym(pluginlib, "devlist");
	e = dlerror();
	if (e){
		printf("%s\nerror searching symbol \"devlist\"\n",e);
		goto plugin_attach_err;
	}
*/
	//	printf("creating plugin\n");
	plugin = plugin_create(dev);
	//	printf("plugin info\n");
	if (!silent) printf("Found plugin: %s (%s)\n", plugin->name(), plugin->desc());

	if (plugin->blklist && !dev->force_probe) {
		devlist = plugin->blklist;
		if (!dev->silent) {
			printf("Devices in blacklist:\n");
			for (int d = 0; devlist[d].ven_ID > 0; d++) { printf("  %s %s*\n", devlist[d].ven, devlist[d].dev); }
		}

		for (int d = 0; !blacklisted && devlist[d].ven_ID > 0; d++) {
			if (!strncmp(dev->ven, devlist[d].ven, strlen(devlist[d].ven)) &&
			    !strncmp(dev->dev, devlist[d].dev, strlen(devlist[d].dev)))
				blacklisted = 1;
		}

		devlist = NULL;
		if (blacklisted) {
			printf("Plugin %s: device '%s' '%s' blacklisted! Detaching plugin...\n", plugin->name(), dev->ven,
			       dev->dev);
			attached = 1;
			plugin_detach();
			return 1;
		}
	} else if (dev->force_probe && plugin->blklist && !dev->silent) {
		printf("Plugin %s: blacklist skipped (force-probe enabled)\n", plugin->name());
	}

	if (!probe_enable && !dev->force_probe && plugin->devlist) {
		devlist = plugin->devlist;
		dev->chk_features = 0;

		if (!dev->silent) {
			printf("Devices supported by this plugin:\n");
			for (int d = 0; devlist[d].ven_ID > 0 && devlist[d].dev_ID > 0; d++) {
				printf("  %s %s\n", devlist[d].ven, devlist[d].dev);
			}
		}

		for (int d = 0; !listed && devlist[d].ven_ID > 0 && devlist[d].dev_ID > 0; d++) {
			if (!strncmp(dev->ven, devlist[d].ven, strlen(devlist[d].ven)) &&
			    !strncmp(dev->dev, devlist[d].dev, strlen(devlist[d].dev))) {
				dev->ven_ID = devlist[d].ven_ID;
				dev->dev_ID = devlist[d].dev_ID;
				dev->chk_features = devlist[d].tests;
				listed = 1;
				if (!silent) printf("device listed as: %s %s\n", devlist[d].ven, devlist[d].dev);
			}
		}
	}

	if (!no_detach && !listed && (!probe_enable || plugin->probe_drive() == DEV_FAIL)) {
		if (!dev->silent) {
			if (probe_enable)
				printf("Device probe failed! detaching plugin\n");
			else
				printf("Device not listed! detaching plugin\n");
		}
		attached = 1;
		plugin_detach();
		return 1;
	}
	attached = 1;
	if (!dev->silent) printf("plugin attached: %s\n", pname);
	return 0;

plugin_attach_err:
	dlclose(pluginlib);

plugin_attach_liberr:
	attached = 0;
	printf("error attaching scan plugin %s\n", pname);
	plugin = NULL;
	plugin_create = NULL;
	plugin_destroy = NULL;
	listed = 0;
	return -1;
}

void qscanner::plugin_detach() {
	if (!dev->silent) printf("detaching plugin...\n");
	if (!attached) return;
	//	if (plugin_destroy!=NULL && plugin!=NULL)
	(*plugin_destroy)(plugin);
	attached = 0;
	dlclose(pluginlib);
	plugin = NULL;
	pluginlib = NULL;
	plugin_create = NULL;
	plugin_destroy = NULL;
}

//int qscanner::plugin_info() {}

const char* qscanner::plugin_name() {
	if (!attached) return NULL;
	return plugin->name();
}

const char* qscanner::plugin_desc() {
	if (!attached) return NULL;
	return plugin->desc();
}
