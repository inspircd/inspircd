/*
 * InspIRCd -- Internet Relay Chat Daemon
 *
 *   Copyright (C) 2026 Kim
 *
 * This file is part of InspIRCd.  InspIRCd is free software: you can
 * redistribute it and/or modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation, version 2.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE.  See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

/// BEGIN CMAKE
/// find_path(IP2LOCATION_INCLUDE_DIR "IP2Location.h")
/// find_library(IP2LOCATION_LIBRARY NAMES "IP2Location")
/// if(IP2LOCATION_INCLUDE_DIR AND IP2LOCATION_LIBRARY)
///   if(NOT FIND_DEPENDENCY_DRY_RUN)
///     target_include_directories(${TARGET} PRIVATE "${IP2LOCATION_INCLUDE_DIR}")
///     target_link_libraries(${TARGET} PRIVATE "${IP2LOCATION_LIBRARY}")
///   endif()
/// else()
///   target_report_error(${TARGET} "Unable to find the IP2Location C library!")
/// endif()
/// END CMAKE


#include <IP2Location.h>

#include <filesystem>

#include "inspircd.h"
#include "extension.h"
#include "modules/geolocation.h"

class GeolocationExtItem final
	: public SimpleExtItem<Geolocation::Location>
{
public:
	GeolocationExtItem(const WeakModulePtr& mod)
		: SimpleExtItem<Geolocation::Location>(mod, "geolocation", ExtensionType::USER)
	{
	}

	std::string ToHuman(const Extensible* container, const ExtensionPtr& item) const noexcept override
	{
		const auto& location = std::static_pointer_cast<Geolocation::Location>(item);
		return location->GetName() + " [" + location->GetCode() + "]";
	}
};

using LocationMap = insp::flat_map<std::string, std::weak_ptr<Geolocation::Location>>;

class GeolocationAPIImpl final
	: public Geolocation::APIBase
{
public:
	GeolocationExtItem ext;
	LocationMap locations;
	IP2Location* db = nullptr;

	GeolocationAPIImpl(const WeakModulePtr& parent)
		: Geolocation::APIBase(parent)
		, ext(parent)
	{
	}

	Geolocation::LocationPtr GetLocation(User* user) override
	{
		// If we have the location cached then use that instead.
		auto location = ext.GetPtr(user);
		if (location)
			return location;

		// Attempt to locate this user.
		location = GetLocation(user->client_sa);
		if (!location)
			return nullptr;

		// We found the user. Cache their location for future use.
		ext.Set(user, location);
		return location;
	}

	Geolocation::LocationPtr GetLocation(irc::sockets::sockaddrs& sa) override
	{
		// Skip trying to look up a UNIX socket.
		if (!sa.is_ip() || !db)
			return nullptr;

		// Attempt to look up the socket address.
		std::string addr = sa.addr();
		IP2LocationRecord* record = IP2Location_get_all(db, addr.data());
		if (!record)
			return nullptr;

		// Attempt to retrieve the country code. Unknown addresses such as
		// private networks are returned as "-" by the IP2Location database.
		std::string code;
		std::string name;
		if (record->country_short && record->country_long)
		{
			code = record->country_short;
			name = record->country_long;
		}
		IP2Location_free_record(record);

		if (code.length() != 2 || !isalpha(static_cast<unsigned char>(code[0])) || !isalpha(static_cast<unsigned char>(code[1])))
			return nullptr;

		// If the country has been seen before then use our cached Location object.
		LocationMap::iterator liter = locations.find(code);
		if (liter != locations.end())
		{
			auto ptr = liter->second.lock();
			if (ptr)
				return ptr; // We have a country already.
		}

		// Create a Location object and cache it.
		auto location = std::make_shared<Geolocation::Location>(code, name);
		locations[code] = location;
		return location;
	}
};

class ModuleGeoIP2Location final
	: public Module
{
private:
	GeolocationAPIImpl geoapi;

public:
	ModuleGeoIP2Location()
		: Module(VENDOR, "Allows the server to perform geolocation lookups on both IP addresses and users.")
		, geoapi(weak_from_this())
	{
	}

	~ModuleGeoIP2Location() override
	{
		if (geoapi.db)
			IP2Location_close(geoapi.db);
	}

	void init() override
	{
		ServerInstance->Logs.Normal(MODNAME, "{} is running against the IP2Location C library version {}",
			MODNAME, IP2Location_lib_version_string());
	}

	void ReadConfig(ConfigStatus& status) override
	{
		const auto& tag = ServerInstance->Config->ConfValue("ip2location");
		const std::string file = ServerInstance->Config->Paths.PrependConfig(tag->getString("file", "IP2LOCATION-LITE-DB1.IPV6.BIN", 1));

		// Try to read the new database. The library prints its own error to
		// stdout when the file can not be opened, so check that it exists first.
		std::error_code ec;
		if (!std::filesystem::is_regular_file(file, ec))
			throw ModuleException(weak_from_this(), "Unable to load the IP2Location database ({}): the file does not exist", file);

		IP2Location* db = IP2Location_open(const_cast<char*>(file.c_str()));
		if (!db)
			throw ModuleException(weak_from_this(), "Unable to load the IP2Location database ({}): not a valid IP2Location BIN file", file);

		// The library accepts some files that are not IP2Location databases, such
		// as a file filled with zero bytes, so check the database type as well.
		if (db->database_type < 1 || db->database_type > 26)
		{
			IP2Location_close(db);
			throw ModuleException(weak_from_this(), "Unable to load the IP2Location database ({}): not a valid IP2Location BIN file", file);
		}

		// Swap the new database with the old database.
		std::swap(db, geoapi.db);

		// Free the old database.
		if (db)
			IP2Location_close(db);
	}

	void OnGarbageCollect() override
	{
		for (LocationMap::iterator iter = geoapi.locations.begin(); iter != geoapi.locations.end(); )
		{
			auto location = iter->second.lock();
			if (!location)
			{
				iter = geoapi.locations.erase(iter);
				continue; // Entry expired.
			}

			ServerInstance->Logs.Debug(MODNAME, "Preserving geolocation data for {} ({}) with use count {}... ",
				location->GetName(), location->GetCode(), location.use_count());
			iter++;
		}
		geoapi.locations.shrink_to_fit();
	}

	void OnChangeRemoteAddress(LocalUser* user) override
	{
		// Unset the extension so that the location of this user is looked
		// up again next time it is requested.
		geoapi.ext.Unset(user);
	}

	void OnModuleRehash(User* user, const std::string& param) override
	{
		if (!insp::casemapped_equals(param, "geolocation"))
			return;

		try
		{
			ConfigStatus status;
			this->ReadConfig(status);
			ServerInstance->SNO.WriteToSnoMask('r', "IP2Location database has been reloaded.");
		}
		catch (const ModuleException& ex)
		{
			ServerInstance->SNO.WriteToSnoMask('r', "Failed to reload the IP2Location database. " + ex.GetReason());
		}
	}
};

MODULE_INIT(ModuleGeoIP2Location)
