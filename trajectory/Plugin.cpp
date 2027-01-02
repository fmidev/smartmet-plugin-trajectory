// ======================================================================
/*!
 * \brief SmartMet Trajectory plugin implementation
 */
// ======================================================================

#include "Plugin.h"
#include <boost/algorithm/string.hpp>
#include <boost/iostreams/filter/gzip.hpp>
#include <boost/iostreams/filtering_stream.hpp>
#include <boost/thread.hpp>
#include <engines/geonames/Engine.h>
#include <engines/querydata/Engine.h>
#include <engines/querydata/Q.h>
#include <macgyver/AnsiEscapeCodes.h>
#include <macgyver/CDT.h>
#include <macgyver/DateTime.h>
#include <macgyver/Exception.h>
#include <macgyver/StringConversion.h>
#include <macgyver/TemplateFormatter.h>
#include <macgyver/TimeFormatter.h>
#include <macgyver/TimeParser.h>
#include <newbase/NFmiFastQueryInfo.h>
#include <newbase/NFmiGlobals.h>
#include <newbase/NFmiGrid.h>
#include <newbase/NFmiLevelType.h>
#include <newbase/NFmiMetTime.h>
#include <newbase/NFmiParameterName.h>
#include <newbase/NFmiPoint.h>
#include <newbase/NFmiProducer.h>
#include <newbase/NFmiString.h>
#include <spine/Convenience.h>
#include <spine/HTTP.h>
#include <spine/HostInfo.h>
#include <spine/Location.h>
#include <spine/Reactor.h>
#include <spine/SmartMet.h>
#include <trajectory/NFmiSingleTrajector.h>
#include <trajectory/NFmiTrajectory.h>
#include <trajectory/NFmiTrajectorySystem.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <vector>

namespace SmartMet
{
namespace Plugin
{
namespace Trajectory
{

namespace  // anonymous
{

// ----------------------------------------------------------------------
/*!
 * \brief Parse the start time of the simulation
 *
 * TODO: Almost duplicate from qdtrajectory.cpp
 */
// ----------------------------------------------------------------------

Fmi::DateTime parse_starttime(const std::string &theStr, unsigned long theTimeStep)
{
  try
  {
    Fmi::DateTime p;

    if (theStr == "now")
      p = Fmi::TimeParser::parse("0");
    else if (theStr != "origintime")
      p = Fmi::TimeParser::parse(theStr);

    // Round up to nearest timestep
    if (!p.is_not_a_date_time() && theTimeStep > 1)
    {
      unsigned long offset =
          boost::numeric_cast<unsigned long>(p.time_of_day().total_seconds()) % (60 * theTimeStep);
      if (offset > 0)
        p += Fmi::Seconds(boost::numeric_cast<long>(60 * theTimeStep - offset));
    }

    return p;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Hash a single trajector
 */
// ----------------------------------------------------------------------

void hash_trajector(Fmi::CDT &hash,
                    uint32_t index,
                    const NFmiSingleTrajector &trajector,
                    unsigned int theTimeStep,
                    bool backwards)
{
  try
  {
    static Fmi::TimeFormatter *isoformatter = Fmi::TimeFormatter::create("iso");
    static Fmi::TimeFormatter *epochformatter = Fmi::TimeFormatter::create("epoch");
    static Fmi::TimeFormatter *stampformatter = Fmi::TimeFormatter::create("timestamp");
    static Fmi::TimeFormatter *sqlformatter = Fmi::TimeFormatter::create("sql");
    static Fmi::TimeFormatter *xmlformatter = Fmi::TimeFormatter::create("xml");

    // Data being printed

    const auto &points = trajector.Points();
    const auto &pressures = trajector.Pressures();
    const auto &heights = trajector.HeightValues();

    // For iteration
    // Note: negating the unsigned timestep directly would produce a huge positive value
    const long step = static_cast<long>(theTimeStep);
    const long timestep = (backwards ? -step : step);

    // Common information

    hash["index"] = index;

    if (index == 0)
      hash["name"] = "Main trajectory";
    else
      hash["name"] = "Plume " + std::to_string(index);

    // Start time

    NFmiMetTime t(trajector.StartTime());
    t.SetTimeStep(1);

    for (uint32_t i = 0; i < points.size(); i++)
    {
      Fmi::CDT &group = hash["points"][i];

      Fmi::DateTime pt = t;

      // Track start and end times
      if (i == 0)
        hash["starttime"] = xmlformatter->format(pt);
      else if (i == points.size() - 1)
        hash["endtime"] = xmlformatter->format(pt);

      group["timestamp"] = stampformatter->format(pt);
      group["epoch"] = epochformatter->format(pt);
      group["isotime"] = isoformatter->format(pt);
      group["sqltime"] = sqlformatter->format(pt);
      group["xmltime"] = xmlformatter->format(pt);

      group["longitude"] = round(10000 * points[i].X()) / 10000;
      group["latitude"] = round(10000 * points[i].Y()) / 10000;
      // Missing values are not set, the templates test haspressure and hasheight and leave
      // the value out (kFloatMissing would be printed as 32700)
      const float pressure = pressures[i];
      const float height = heights[i];
      group["haspressure"] = (pressure != kFloatMissing ? 1 : 0);
      group["hasheight"] = (height != kFloatMissing ? 1 : 0);
      // Round in double precision, a rounded float would print as for example 458.200012207
      if (pressure != kFloatMissing)
        group["pressure"] = std::round(10.0 * pressure) / 10.0;
      if (height != kFloatMissing)
        group["height"] = std::round(10.0 * height) / 10.0;

      t.ChangeByMinutes(timestep);
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Easier representation for direction
 */
// ----------------------------------------------------------------------

int pretty_direction(FmiDirection dir)
{
  try
  {
    // This newbase enum is hideous
    switch (dir)
    {
      case kForward:
        return 1;
      case kBackward:
        return -1;
      default:
        throw Fmi::Exception(BCP, "Invalid trajectory direction encountered");
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Build template hash of the results
 *
 * We assume the input hash is clear.
 *
 * General structure:
 *
 *  direction
 *  producer
 *  trajectory
 *  list<plumes>
 *
 * Trajectory contains points only:
 *
 *  time
 *  longitude
 *  latitude
 *  pressure
 *  height
 */
// ----------------------------------------------------------------------

void build_hash(Fmi::CDT &hash,
                const NFmiTrajectory &trajectory,
                bool tessellate,
                bool extrude,
                unsigned int plumecount,
                unsigned int timestep,
                bool backwards)

{
  try
  {
    hash["direction"] = pretty_direction(trajectory.Direction());
    hash["producer"] = trajectory.Producer().GetName().CharPtr();
    hash["pressure"] = trajectory.PressureLevel();
    hash["longitude"] = trajectory.LatLon().X();
    hash["latitude"] = trajectory.LatLon().Y();

    hash["kml"]["tessellate"] = tessellate ? 1 : 0;
    hash["kml"]["extrude"] = extrude ? 1 : 0;

    if (plumecount > 0)
    {
      hash["plume"]["radius"] = trajectory.StartLocationRangeInKM();
      hash["plume"]["disturbance"] = trajectory.PlumeProbFactor();
      hash["plume"]["interval"] = trajectory.StartTimeRangeInMinutes();
      hash["plume"]["range"] = trajectory.StartPressureLevelRange();
    }

    Fmi::CDT &tgroup = hash["trajectories"];

    uint32_t index = 0;
    hash_trajector(tgroup[index], index, trajectory.MainTrajector(), timestep, backwards);

    if (trajectory.PlumesUsed())
    {
      const auto &plumes = trajectory.PlumeTrajectories();
      for (const auto &traj : plumes)
      {
        ++index;
        hash_trajector(tgroup[index], index, *traj, timestep, backwards);
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Establish template file
 */
// ----------------------------------------------------------------------

std::string template_filename(const std::string &theFormat, const Config &theConfig)
{
  try
  {
    // The format names a template file. It is an identifier (kml, gpx, xml, ...);
    // reject path separators and dots so a request cannot select an arbitrary
    // *.tmpl elsewhere on the host or probe for file existence. (Path traversal.)
    if (theFormat.empty() ||
        theFormat.find_first_of("/\\") != std::string::npos ||
        theFormat.find('.') != std::string::npos)
      throw Fmi::Exception(BCP, "Invalid format '" + theFormat + "'");

    return (theConfig.defaultTemplateDirectory() + "/" + theFormat + ".tmpl");
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Format the result
 */
// ----------------------------------------------------------------------

std::string format_result(const std::shared_ptr<NFmiTrajectory> &trajectory,
                          const Fmi::TemplateFactory &theTemplateFactory,
                          const Config &theConfig,
                          const std::string &theFormat,
                          bool tessellate,
                          bool extrude,
                          unsigned int plumecount,
                          unsigned int timestep,
                          bool backwards)
{
  try
  {
    if (theFormat == "debug")
      return trajectory->ToXMLStr();

    // Get the output template

    std::string tmpl = template_filename(theFormat, theConfig);

    if (!std::filesystem::exists(tmpl))
      throw Fmi::Exception(BCP, "Unknown format '" + theFormat + "'");

    // Build the hash

    Fmi::CDT hash;
    build_hash(hash, *trajectory, tessellate, extrude, plumecount, timestep, backwards);

    // Format data using the template

    std::ostringstream output;
    std::ostringstream log;
    try
    {
      auto formatter = theTemplateFactory.get(tmpl);
      formatter->process(hash, output, log);
    }
    catch (...)
    {
      throw Fmi::Exception(BCP, "Failed to process the trajectories for output: " + log.str());
    }

    return output.str();
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Mime-type for the requested data format
 */
// ----------------------------------------------------------------------

std::string mime_type(const Config &theConfig, const SmartMet::Spine::HTTP::Request &theRequest)
{
  try
  {
    std::string format = SmartMet::Spine::optional_string(theRequest.getParameter("format"),
                                                          theConfig.defaultFormat());

    if (format == "kml" || format == "kmlx")
      return "application/vnd.google-earth.kml+xml";
    if (format == "kmz" || format == "kmzx")
      return "application/vnd.google-earth.kmz";
    if (format == "gpx")
      return "application/gpx+xml";
    if (format == "xml")
      return "application/xml";
    if (format == "debug")
      return "application/xml";

    // Unknown format - return best guess

    return "application/xml";
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Is the format compressed?
 */
// ----------------------------------------------------------------------

bool is_compressed_format(const std::string &theFormat)
{
  try
  {
    return (theFormat == "kmz" || theFormat == "kmzx");
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Find maximum value at a location
 */
// ----------------------------------------------------------------------

float maximum_value_vertically(NFmiFastQueryInfo &theQ,
                               const NFmiPoint &thePoint,
                               const NFmiMetTime &theTime)
{
  try
  {
    float pmax = kFloatMissing;
    for (theQ.ResetLevel(); theQ.NextLevel();)
    {
      float value = theQ.InterpolatedValue(thePoint, theTime);
      if (pmax == kFloatMissing)
        pmax = value;
      else if (value != kFloatMissing)
        pmax = std::max(pmax, value);
    }
    return pmax;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Bound the simulation parameters
 *
 * Prevents a resource-exhaustion DoS and a timestep=0 division by zero.
 */
// ----------------------------------------------------------------------

void validate_simulation_size(unsigned long timestep,
                              unsigned long length,
                              unsigned long plumecount)
{
  if (timestep == 0)
    throw Fmi::Exception(BCP, "timestep must be greater than zero");
  // A huge timestep would make 60*timestep wrap to zero in the start time rounding
  if (timestep > 24UL * 60UL)
    throw Fmi::Exception(BCP, "timestep (minutes) is too large")
        .addParameter("timestep", Fmi::to_string(timestep))
        .addParameter("maximum", Fmi::to_string(24UL * 60UL));
  if (length > 24UL * 31UL)
    throw Fmi::Exception(BCP, "length (simulation hours) is too large")
        .addParameter("length", Fmi::to_string(length))
        .addParameter("maximum", Fmi::to_string(24UL * 31UL));
  if (plumecount > 5000)
    throw Fmi::Exception(BCP, "plumes count is too large")
        .addParameter("plumes", Fmi::to_string(plumecount))
        .addParameter("maximum", "5000");

  // The individual limits above still allow a huge total number of simulated points,
  // limit the product too. The values are bounded above, so this cannot overflow.
  const unsigned long max_points = 250000;
  const unsigned long steps = length * 60 / timestep + 1;
  if (steps * (plumecount + 1) > max_points)
    throw Fmi::Exception(BCP, "simulation size (steps * (plumes + 1)) is too large")
        .addParameter("steps", Fmi::to_string(steps))
        .addParameter("plumes", Fmi::to_string(plumecount))
        .addParameter("maximum", Fmi::to_string(max_points));
}

// ----------------------------------------------------------------------
/*!
 * \brief Verify the data has what the simulation needs at its start
 *
 * Without these the simulation would produce an empty or a one point product.
 * The checks are the same as in qdtrajectory.
 */
// ----------------------------------------------------------------------

void check_simulation_start(NFmiFastQueryInfo &info, const NFmiTrajectory &trajectory)
{
  if (!info.Param(kFmiWindSpeedMS) || !info.Param(kFmiWindDirection))
    throw Fmi::Exception(BCP, "The data has no wind speed and direction");

  if (info.SizeLevels() > 1 && !info.Param(kFmiVelocityPotential) &&
      !info.Param(kFmiVerticalVelocityMMS))
    throw Fmi::Exception(BCP, "The data has no vertical velocity");

  if (trajectory.Isentropic() && !info.Param(kFmiPotentialTemperature))
    throw Fmi::Exception(BCP, "Isentropic trajectories need potential temperature in the data");

  const NFmiPoint &latlon = trajectory.LatLon();
  if (!info.IsGrid() || !info.Grid()->IsInside(latlon))
  {
    std::ostringstream msg;
    msg << "The simulation start " << latlon.X() << "," << latlon.Y()
        << " is outside the data area";
    throw Fmi::Exception(BCP, msg.str());
  }

  if (!info.IsInside(trajectory.Time()))
    throw Fmi::Exception(BCP,
                         "The simulation start time " +
                             std::string(trajectory.Time().ToStr(kYYYYMMDDHHMM).CharPtr()) +
                             " is outside the data times");
}

// ----------------------------------------------------------------------
/*!
 * \brief Set the start pressure (range) from the start height (range)
 */
// ----------------------------------------------------------------------

void set_start_height(NFmiTrajectory &trajectory,
                      NFmiFastQueryInfo &info,
                      double height,
                      double heightrange)
{
  if (!info.Param(kFmiPressure))
    throw Fmi::Exception(BCP, "Forecast data missing parameter Pressure");

  // maximum pressure = lowest level value, but we do not know the order of the levels
  float pmax = maximum_value_vertically(info, trajectory.LatLon(), trajectory.Time());

  if (heightrange <= 0)
  {
    double p = info.HeightValue(height, trajectory.LatLon(), trajectory.Time());
    if (p == kFloatMissing)
      trajectory.PressureLevel(pmax);
    else
      trajectory.PressureLevel(p);
  }
  else
  {
    float dz = heightrange / 2;
    float p1 = info.HeightValue(height - dz, trajectory.LatLon(), trajectory.Time());
    float p2 = info.HeightValue(height + dz, trajectory.LatLon(), trajectory.Time());

    if (p2 == kFloatMissing)
      p2 = pmax;
    if (p1 == kFloatMissing)
      p1 = pmax;

    trajectory.PressureLevel((p1 + p2) / 2);
    trajectory.StartPressureLevelRange((p1 - p2) / 2);
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Gzip compress a string
 */
// ----------------------------------------------------------------------

std::string gzip_compress(const std::string &theString)
{
  boost::iostreams::filtering_stream<boost::iostreams::output> filter;
  std::ostringstream out;
  filter.push(boost::iostreams::gzip_compressor());
  filter.push(out);
  filter << theString;
  // Closing the filter writes the end of the compressed data
  filter.reset();
  return out.str();
}

}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Perform a Trajectory query
 */
// ----------------------------------------------------------------------

std::string Trajectory::Plugin::query(const SmartMet::Spine::Reactor& /* theReactor */,
                                      const SmartMet::Spine::HTTP::Request &theRequest,
                                      const SmartMet::Spine::HTTP::Response& /* theResponse */)
{
  try
  {
    // Parse generic location options

    SmartMet::Engine::Geonames::LocationOptions loptions(itsGeoEngine->parseLocations(theRequest));

    if (loptions.locations().empty())
      throw Fmi::Exception(BCP, "No location selected for the simulation");

    if (loptions.locations().size() > 1)
      throw Fmi::Exception(BCP, "Currently only one simulation location is supported");

    // Plugin specific settings

    auto producer = SmartMet::Spine::optional_string(theRequest.getParameter("model"),
                                                     itsConfig.defaultModel());

    std::string format = SmartMet::Spine::optional_string(theRequest.getParameter("format"),
                                                          itsConfig.defaultFormat());

    unsigned long timestep = SmartMet::Spine::optional_unsigned_long(
        theRequest.getParameter("timestep"), itsConfig.defaultTimeStep());

    unsigned long length = SmartMet::Spine::optional_unsigned_long(
        theRequest.getParameter("length"), itsConfig.defaultSimulationLength());

    unsigned long plumecount =
        SmartMet::Spine::optional_unsigned_long(theRequest.getParameter("plumes"), 0);

    // Bound the simulation parameters to prevent a resource-exhaustion DoS and a
    // timestep=0 division by zero. The number of integration steps is roughly
    // length*60/timestep and each plume multiplies the work, so all three are capped
    // to generous but finite values (a legitimate trajectory is at most a few weeks
    // long with a handful of thousand plumes).
    validate_simulation_size(timestep, length, plumecount);

    double plumedisturbance = SmartMet::Spine::optional_double(
        theRequest.getParameter("disturbance"), itsConfig.defaultPlumeDisturbance());

    double pressure = SmartMet::Spine::optional_double(theRequest.getParameter("pressure"),
                                                       itsConfig.defaultPressure());

    double plumeradius = SmartMet::Spine::optional_double(theRequest.getParameter("radius"),
                                                          itsConfig.defaultPlumeRadius());

    double plumerange = SmartMet::Spine::optional_double(theRequest.getParameter("range"),
                                                         itsConfig.defaultPlumePressureRange());

    unsigned int plumeinterval = SmartMet::Spine::optional_unsigned_long(
        theRequest.getParameter("interval"), itsConfig.defaultPlumeInterval());
    bool isentropic = SmartMet::Spine::optional_bool(theRequest.getParameter("isentropic"),
                                                     itsConfig.defaultIsentropic());

    bool tessellate = SmartMet::Spine::optional_bool(theRequest.getParameter("tessellate"),
                                                     itsConfig.defaultKmlTessellate());

    bool extrude = SmartMet::Spine::optional_bool(theRequest.getParameter("extrude"),
                                                  itsConfig.defaultKmlExtrude());

    bool backwards = SmartMet::Spine::optional_bool(theRequest.getParameter("backwards"), false);

    // Start time parsing is a bit special

    Fmi::DateTime starttime = parse_starttime(
        SmartMet::Spine::optional_string(theRequest.getParameter("starttime"), "now"), timestep);

    // Get the data to run the model with

    auto q = itsQEngine->get(producer);

    // Verify level type

    auto leveltype = q->levelType();
    if (leveltype != kFmiHybridLevel && leveltype != kFmiPressureLevel)
      throw Fmi::Exception(BCP, "Selected model does not contain hybrid or pressure level data");

    // Calculate the trajectories

    auto trajectory = std::make_shared<NFmiTrajectory>();

    // Copy producer information
    trajectory->Producer(*q->info()->Producer());

    // Time settings

    trajectory->TimeStepInMinutes(boost::numeric_cast<int>(timestep));
    trajectory->TimeLengthInHours(boost::numeric_cast<int>(length));

    // Plume initial dispersion radius, start time interval, and pressure distribution
    trajectory->StartLocationRangeInKM(plumeradius);
    trajectory->StartTimeRangeInMinutes(boost::numeric_cast<int>(plumeinterval));
    trajectory->StartPressureLevelRange(plumerange);

    // Follow potential temperature
    trajectory->Isentropic(isentropic);

    // Forward or backward in time
    trajectory->Direction(backwards ? kBackward : kForward);

    // Point of interest
    const auto &loc = *loptions.locations().front().loc;
    trajectory->LatLon(NFmiPoint(loc.longitude, loc.latitude));

    // Start time is given or is the origin time
    if (starttime.is_not_a_date_time())
      trajectory->Time(q->originTime());
    else
      trajectory->Time(starttime);

    // Plume mode, disturbance factor as a percentage, plume size
    trajectory->PlumesUsed(plumecount > 0);
    trajectory->PlumeParticleCount(boost::numeric_cast<int>(plumecount));
    trajectory->PlumeProbFactor(plumedisturbance);
    trajectory->PressureLevel(pressure);

    // Handle height input

    double height = SmartMet::Spine::optional_double(theRequest.getParameter("height"), -1);

    if (height > 0)
    {
      double heightrange =
          SmartMet::Spine::optional_double(theRequest.getParameter("heightrange"), -1);

      auto info = q->info();
      set_start_height(*trajectory, *info, height, heightrange);
    }

    // Calculate the trajectories
    auto qi = q->info();
    check_simulation_start(*qi, *trajectory);
    NFmiTrajectorySystem::CalculateTrajectory(trajectory, qi);

    // Convert the results to a string

    std::string result = format_result(trajectory,
                                       itsTemplateFactory,
                                       itsConfig,
                                       format,
                                       tessellate,
                                       extrude,
                                       plumecount,
                                       timestep,
                                       backwards);

    // Compress if so requested

    if (!is_compressed_format(format))
      return result;

    return gzip_compress(result);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Main content handler
 */
// ----------------------------------------------------------------------

void Plugin::requestHandler(SmartMet::Spine::Reactor &theReactor,
                            const SmartMet::Spine::HTTP::Request &theRequest,
                            SmartMet::Spine::HTTP::Response &theResponse)
{
  bool isdebug = false;

  try
  {
    using Fmi::DateTime;

    isdebug = ("debug" == SmartMet::Spine::optional_string(theRequest.getParameter("format"), ""));

    // Default expiration time

    const int expires_seconds = 60;

    // Now

    Fmi::DateTime t_now = Fmi::SecondClock::universal_time();

    std::string response = query(theReactor, theRequest, theResponse);
    theResponse.setStatus(SmartMet::Spine::HTTP::Status::ok);
    theResponse.setContent(response);

    // Build cache expiration time info

    Fmi::DateTime t_expires = t_now + Fmi::Seconds(expires_seconds);

    // The headers themselves

    std::shared_ptr<Fmi::TimeFormatter> tformat(Fmi::TimeFormatter::create("http"));

    std::string cachecontrol = "public, max-age=" + std::to_string(expires_seconds);
    std::string expiration = tformat->format(t_expires);
    std::string modification = tformat->format(t_now);

    theResponse.setHeader("Cache-Control", cachecontrol);
    theResponse.setHeader("Expires", expiration);
    theResponse.setHeader("Last-Modified", modification);

    theResponse.setHeader("Content-type", mime_type(itsConfig, theRequest) + "; charset=UTF-8");

    if (response.empty())
    {
      std::cerr << "Warning: Empty input for request " << theRequest.getQueryString() << " from "
                << theRequest.getClientIP() << '\n';
    }

#ifdef MYDEBUG
    std::cout << "Output:\n" << response << '\n';
#endif
  }

  catch (...)
  {
    // Catching all exceptions

    Fmi::Exception ex(BCP, "Request processing exception!", nullptr);
    ex.addParameter("URI", theRequest.getURI());
    ex.addParameter("ClientIP", theRequest.getClientIP());
    ex.addParameter("ClientIP", Spine::HostInfo::getHostName(theRequest.getClientIP()));
    ex.printError();

    if (isdebug)
    {
      // Delivering the exception information as HTTP content
      std::string fullMessage = ex.getHtmlStackTrace();
      theResponse.setContent(fullMessage);
      theResponse.setStatus(Spine::HTTP::Status::ok);
    }
    else
    {
      theResponse.setStatus(Spine::HTTP::Status::bad_request);
    }

    // Adding the first exception information into the response header

    std::string firstMessage = ex.what();
    boost::algorithm::replace_all(firstMessage, "\n", " ");
    firstMessage = firstMessage.substr(0, 300);
    theResponse.setHeader("X-TrajectoryPlugin-Error", firstMessage);
  }

}  // namespace Trajectory

// ----------------------------------------------------------------------
/*!
 * \brief Plugin constructor
 */
// ----------------------------------------------------------------------

Plugin::Plugin(SmartMet::Spine::Reactor *theReactor, const char *theConfig)
    : itsModuleName("Trajectory"), itsConfig(theConfig), itsReactor(theReactor)
{
  try
  {
    if (theReactor->getRequiredAPIVersion() != SMARTMET_API_VERSION)
    {
      std::cerr << ANSI_BOLD_ON << ANSI_FG_RED
                << "*** Trajectory Plugin and Server SmartMet API version mismatch ***"
                << ANSI_FG_DEFAULT << ANSI_BOLD_OFF << '\n';
      return;
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Initialize in a separate thread due to PostGIS slowness
 */
// ----------------------------------------------------------------------

void Plugin::init()
{
  using namespace boost::placeholders;

  try
  {
    /* QEngine */

    itsQEngine = itsReactor->getEngine<SmartMet::Engine::Querydata::Engine>("Querydata", nullptr);

    /* GeoEngine */

    itsGeoEngine = itsReactor->getEngine<SmartMet::Engine::Geonames::Engine>("Geonames", nullptr);

    /* Register handler */

    if (!itsReactor->addContentHandler(this,
                                       Spine::Reactor::HandlerOptions(itsConfig.defaultUrl()),
                                       [this](Spine::Reactor &theReactor,
                                              const Spine::HTTP::Request &theRequest,
                                              Spine::HTTP::Response &theResponse) {
                                         callRequestHandler(theReactor, theRequest, theResponse);
                                       }))
      throw Fmi::Exception(BCP, "Failed to register trajectory content handler");
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Shutdown the plugin
 */
// ----------------------------------------------------------------------

void Plugin::shutdown()
{
  std::cout << "  -- Shutdown requested (trajectory)\n";
}

// ----------------------------------------------------------------------
/*!
 * \brief Return the plugin name
 */
// ----------------------------------------------------------------------

const std::string &Plugin::getPluginName() const
{
  return itsModuleName;
}
// ----------------------------------------------------------------------
/*!
 * \brief Return the required version
 */
// ----------------------------------------------------------------------

int Plugin::getRequiredAPIVersion() const
{
  return SMARTMET_API_VERSION;
}

}  // namespace Trajectory
}  // namespace Plugin
}  // namespace SmartMet

/*
 * Server knows us through the 'SmartMetPlugin' virtual interface, which
 * the 'Plugin' class implements.
 */

extern "C" SmartMetPlugin *create(SmartMet::Spine::Reactor *them, const char *config)
{
  return new SmartMet::Plugin::Trajectory::Plugin(them, config);
}

extern "C" void destroy(SmartMetPlugin *us)
{
  // This will call 'Plugin::~Plugin()' since the destructor is virtual
  delete us;
}

// ======================================================================
