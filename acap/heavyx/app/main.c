#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <glib.h>
#include <glib/gi18n.h>
#include <glib-unix.h>
#include <signal.h>
#include <unistd.h>
#include <malloc.h>        /* mallinfo2 - heap actually handed out by malloc */
#include <sys/resource.h>  /* getrusage - peak RSS high-water mark */
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <errno.h>

#include "ACAP.h"
#include "Model.h"
#include "Video.h"
#include "cJSON.h"
#include "Output.h"
#include "Output_helpers.h"
#include "Output_http.h"
#include "MQTT.h"
#include "OVERLAY.h"
#include "PTZ.h"


#define LOG(fmt, args...)    { syslog(LOG_INFO, fmt, ## args); printf(fmt, ## args);}
#define LOG_WARN(fmt, args...)    { syslog(LOG_WARNING, fmt, ## args); printf(fmt, ## args);}
//#define LOG_TRACE(fmt, args...)    { syslog(LOG_INFO, fmt, ## args); printf(fmt, ## args); }
#define LOG_TRACE(fmt, args...)    {}

#define APP_PACKAGE	"heavyx"

cJSON* settings = 0;
cJSON* model = 0;
static int restartPending = 0;

static int point_in_polygon(cJSON* points, double px, double py) {
	if (!points || !cJSON_IsArray(points) || cJSON_GetArraySize(points) < 3)
		return 0;

	int inside = 0;
	int count = cJSON_GetArraySize(points);
	for (int i = 0, j = count - 1; i < count; j = i++) {
		cJSON* pi = cJSON_GetArrayItem(points, i);
		cJSON* pj = cJSON_GetArrayItem(points, j);
		if (!cJSON_IsObject(pi) || !cJSON_IsObject(pj))
			continue;

		double xi = cJSON_GetObjectItem(pi, "x") ? cJSON_GetObjectItem(pi, "x")->valuedouble : 0.0;
		double yi = cJSON_GetObjectItem(pi, "y") ? cJSON_GetObjectItem(pi, "y")->valuedouble : 0.0;
		double xj = cJSON_GetObjectItem(pj, "x") ? cJSON_GetObjectItem(pj, "x")->valuedouble : 0.0;
		double yj = cJSON_GetObjectItem(pj, "y") ? cJSON_GetObjectItem(pj, "y")->valuedouble : 0.0;

		if (((yi > py) != (yj > py)) &&
			(px < (xj - xi) * (py - yi) / (((yj - yi) == 0.0) ? 1e-9 : (yj - yi)) + xi)) {
			inside = !inside;
		}
	}

	return inside;
}

static cJSON* rect_to_polygon(int x1, int y1, int x2, int y2) {
	cJSON* polygon = cJSON_CreateArray();
	if (!polygon)
		return NULL;

	cJSON* p1 = cJSON_CreateObject();
	cJSON* p2 = cJSON_CreateObject();
	cJSON* p3 = cJSON_CreateObject();
	cJSON* p4 = cJSON_CreateObject();
	if (!p1 || !p2 || !p3 || !p4) {
		cJSON_Delete(p1);
		cJSON_Delete(p2);
		cJSON_Delete(p3);
		cJSON_Delete(p4);
		cJSON_Delete(polygon);
		return NULL;
	}

	cJSON_AddNumberToObject(p1, "x", x1);
	cJSON_AddNumberToObject(p1, "y", y1);
	cJSON_AddNumberToObject(p2, "x", x2);
	cJSON_AddNumberToObject(p2, "y", y1);
	cJSON_AddNumberToObject(p3, "x", x2);
	cJSON_AddNumberToObject(p3, "y", y2);
	cJSON_AddNumberToObject(p4, "x", x1);
	cJSON_AddNumberToObject(p4, "y", y2);

	cJSON_AddItemToArray(polygon, p1);
	cJSON_AddItemToArray(polygon, p2);
	cJSON_AddItemToArray(polygon, p3);
	cJSON_AddItemToArray(polygon, p4);
	return polygon;
}

static int polygon_list_contains_point(cJSON* list, double px, double py) {
	if (!list || !cJSON_IsArray(list))
		return 0;

	cJSON* item = NULL;
	cJSON_ArrayForEach(item, list) {
		if (!cJSON_IsObject(item))
			continue;

		cJSON* active = cJSON_GetObjectItem(item, "active");
		if (active && cJSON_IsBool(active) && !cJSON_IsTrue(active))
			continue;

		cJSON* polygon = cJSON_GetObjectItem(item, "polygon");
		if (point_in_polygon(polygon, px, py))
			return 1;
	}

	return 0;
}

static int label_is_active(cJSON* settingsObj, const char* label) {
	if (!settingsObj || !label)
		return 1;

	cJSON* ignore = cJSON_GetObjectItem(settingsObj, "ignore");
	if (!ignore || !cJSON_IsArray(ignore))
		return 1;

	cJSON* item = NULL;
	cJSON_ArrayForEach(item, ignore) {
		if (cJSON_IsString(item) && item->valuestring && strcmp(item->valuestring, label) == 0)
			return 0;
	}

	return 1;
}

static GMainLoop *main_loop = NULL;
static int exit_code = 0;

/* Leaves through the normal shutdown path, so overlays and larod are released,
 * and lets runMode "respawn" start the app again. Used where only a fresh
 * process helps: VDO and larod need setting up from scratch after an error. */
static void restart_app(const char* reason) {
	LOG_WARN("Restarting the app: %s\n", reason);
	exit_code = 1;
	if (main_loop)
		g_main_loop_quit(main_loop);
}

static gboolean restart_acap_cb(gpointer user_data) {
	restart_app((const char*)user_data);
	return G_SOURCE_REMOVE;
}

static int obj_int(cJSON* object, const char* name, int fallback) {
	cJSON* item = object ? cJSON_GetObjectItem(object, name) : NULL;
	return item && cJSON_IsNumber(item) ? item->valueint : fallback;
}

/* Runs on the main loop, see ACAP_Run_On_Main */
static void set_model_description(void* text) {
	if (cJSON_GetObjectItem(settings, "modelDescription"))
		cJSON_ReplaceItemInObject(settings, "modelDescription", cJSON_CreateString(text));
	else
		cJSON_AddStringToObject(settings, "modelDescription", text);
}

static void migrate_legacy_regions_to_polygons(cJSON* settingsObj) {
	int changed = 0;
	if (!settingsObj)
		return;

	if (!cJSON_GetObjectItem(settingsObj, "modelDescription")) {
		cJSON_AddStringToObject(settingsObj, "modelDescription", "");
		changed = 1;
	}

	cJSON* aoiPolygon = cJSON_GetObjectItem(settingsObj, "aoi_polygon");
	if (!aoiPolygon || !cJSON_IsArray(aoiPolygon) || cJSON_GetArraySize(aoiPolygon) < 3) {
		cJSON* aoi = cJSON_GetObjectItem(settingsObj, "aoi");
		if (aoi) {
			int x1 = cJSON_GetObjectItem(aoi, "x1") ? cJSON_GetObjectItem(aoi, "x1")->valueint : 0;
			int y1 = cJSON_GetObjectItem(aoi, "y1") ? cJSON_GetObjectItem(aoi, "y1")->valueint : 0;
			int x2 = cJSON_GetObjectItem(aoi, "x2") ? cJSON_GetObjectItem(aoi, "x2")->valueint : 0;
			int y2 = cJSON_GetObjectItem(aoi, "y2") ? cJSON_GetObjectItem(aoi, "y2")->valueint : 0;
			if (x2 > x1 && y2 > y1) {
				cJSON* polygon = rect_to_polygon(x1, y1, x2, y2);
				if (polygon) {
					if (aoiPolygon)
						cJSON_ReplaceItemInObject(settingsObj, "aoi_polygon", polygon);
					else
						cJSON_AddItemToObject(settingsObj, "aoi_polygon", polygon);
					changed = 1;
				}
			}
		}
	}

	cJSON* excludePolygons = cJSON_GetObjectItem(settingsObj, "exclude_polygons");
	if (!excludePolygons || !cJSON_IsArray(excludePolygons)) {
		excludePolygons = cJSON_CreateArray();
		if (excludePolygons) {
			if (cJSON_GetObjectItem(settingsObj, "exclude_polygons"))
				cJSON_ReplaceItemInObject(settingsObj, "exclude_polygons", excludePolygons);
			else
				cJSON_AddItemToObject(settingsObj, "exclude_polygons", excludePolygons);
			changed = 1;
		}
	}

	if (excludePolygons && cJSON_GetArraySize(excludePolygons) == 0) {
		cJSON* exclude = cJSON_GetObjectItem(settingsObj, "exclude");
		if (exclude) {
			int x1 = cJSON_GetObjectItem(exclude, "x1") ? cJSON_GetObjectItem(exclude, "x1")->valueint : 0;
			int y1 = cJSON_GetObjectItem(exclude, "y1") ? cJSON_GetObjectItem(exclude, "y1")->valueint : 0;
			int x2 = cJSON_GetObjectItem(exclude, "x2") ? cJSON_GetObjectItem(exclude, "x2")->valueint : 0;
			int y2 = cJSON_GetObjectItem(exclude, "y2") ? cJSON_GetObjectItem(exclude, "y2")->valueint : 0;
			if (x2 > x1 && y2 > y1) {
				cJSON* polygon = rect_to_polygon(x1, y1, x2, y2);
				cJSON* zone = cJSON_CreateObject();
				if (polygon && zone) {
					cJSON_AddNumberToObject(zone, "id", 1);
					cJSON_AddStringToObject(zone, "name", "Exclude 1");
					cJSON_AddBoolToObject(zone, "active", 1);
					cJSON_AddItemToObject(zone, "polygon", polygon);
					cJSON_AddItemToArray(excludePolygons, zone);
					changed = 1;
				} else {
					cJSON_Delete(zone);
					cJSON_Delete(polygon);
				}
			}
		}
	}

	if (changed) {
		ACAP_Set_Config("settings", settingsObj);
		ACAP_FILE_Write("localdata/settings.json", settingsObj);
	}
}

static void HTTP_ENDPOINT_model(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request) {
	const char* method = ACAP_HTTP_Get_Method(request);
	if (!method) {
		ACAP_HTTP_Respond_Error(response, 400, "Invalid request method");
		return;
	}

	if (strcmp(method, "GET") == 0) {
		cJSON* payload = model ? cJSON_Duplicate(model, 1) : cJSON_CreateObject();
		if (!payload)
			payload = cJSON_CreateObject();

		cJSON* description = settings ? cJSON_GetObjectItem(settings, "modelDescription") : NULL;
		/* An upload that did not load is still there, and wins again at the
		 * next start: the page has to offer to remove it. */
		cJSON_AddBoolToObject(payload, "uploaded",
			ACAP_FILE_Exists("localdata/model.tflite") || ACAP_FILE_Exists("localdata/labels.txt"));
		cJSON_AddBoolToObject(payload, "rejected", ACAP_FILE_Exists(MODEL_REJECTED_PATH));
		cJSON* status = ACAP_STATUS_Copy("model", "error");
		if (status)
			cJSON_AddItemToObject(payload, "error", status);
		cJSON_AddStringToObject(payload, "description", (description && cJSON_IsString(description) && description->valuestring) ? description->valuestring : "");
		ACAP_HTTP_Respond_JSON(response, payload);
		cJSON_Delete(payload);
		return;
	}

	if (strcmp(method, "POST") == 0) {
		const char* contentType = ACAP_HTTP_Get_Content_Type(request);
		if (!contentType || strstr(contentType, "application/json") == NULL) {
			ACAP_HTTP_Respond_Error(response, 415, "Unsupported media type");
			return;
		}

		if (!request->postData || request->postDataLength == 0) {
			ACAP_HTTP_Respond_Error(response, 400, "Missing POST data");
			return;
		}

		cJSON* payload = cJSON_Parse(request->postData);
		if (!payload) {
			ACAP_HTTP_Respond_Error(response, 400, "Invalid JSON payload");
			return;
		}

		int restartNeeded = 0;

		/* An uploaded model wins over the built-in one for good, including
		 * over a newer one that arrives with an app update. This undoes it. */
		if (cJSON_IsTrue(cJSON_GetObjectItem(payload, "restore_builtin"))) {
			if (ACAP_FILE_Exists("localdata/model.tflite"))
				restartNeeded |= ACAP_FILE_Delete("localdata/model.tflite");
			if (ACAP_FILE_Exists("localdata/labels.txt"))
				restartNeeded |= ACAP_FILE_Delete("localdata/labels.txt");
		}

		if (restartNeeded || cJSON_GetObjectItem(payload, "tflite_b64"))
			if (ACAP_FILE_Exists(MODEL_REJECTED_PATH))
				ACAP_FILE_Delete(MODEL_REJECTED_PATH);

		cJSON* tfliteB64 = cJSON_GetObjectItem(payload, "tflite_b64");
		cJSON* labelsContent = cJSON_GetObjectItem(payload, "labels_content");
		if (tfliteB64 && cJSON_IsString(tfliteB64) && tfliteB64->valuestring && tfliteB64->valuestring[0]) {
			gsize modelLength = 0;
			guchar* modelData = g_base64_decode(tfliteB64->valuestring, &modelLength);
			/* Every .tflite file carries "TFL3" at byte 4 */
			int valid = modelData && modelLength > 8 && memcmp(modelData + 4, "TFL3", 4) == 0;
			int saved = valid && ACAP_FILE_WriteBinary("localdata/model.tflite", modelData, modelLength);
			g_free(modelData);
			if (!saved) {
				cJSON_Delete(payload);
				if (valid) {
					ACAP_HTTP_Respond_Error(response, 500, "Failed to write uploaded TFLite model");
				} else {
					ACAP_HTTP_Respond_Error(response, 400, "The uploaded file is not a TFLite model");
				}
				return;
			}
			restartNeeded = 1;
		}

		if (labelsContent && cJSON_IsString(labelsContent) && labelsContent->valuestring) {
			if (!ACAP_FILE_WriteData("localdata/labels.txt", labelsContent->valuestring)) {
				cJSON_Delete(payload);
				ACAP_HTTP_Respond_Error(response, 500, "Failed to write uploaded labels file");
				return;
			}
			restartNeeded = 1;
		}

		cJSON* description = cJSON_GetObjectItem(payload, "description");
		if (description && cJSON_IsString(description) && description->valuestring &&
			ACAP_Run_On_Main(set_model_description, description->valuestring))
			ACAP_FILE_Write("localdata/settings.json", settings);
		cJSON_Delete(payload);

		if (restartNeeded && !restartPending) {
			restartPending = 1;
			g_timeout_add(800, restart_acap_cb, "model changed");
		}

		ACAP_HTTP_Respond_Text(response, restartNeeded ? "Model update accepted. Restarting ACAP." : "Model settings saved.");
		return;
	}

	ACAP_HTTP_Respond_Error(response, 405, "Method Not Allowed - Use GET or POST");
}

void
ConfigUpdate( const char *setting, cJSON* data) {
	LOG_TRACE("<%s\n",__func__);
	if(!setting || !data)
		return;
	char *json = cJSON_PrintUnformatted(data);
	if( json ) {
		free(json);
	}
	LOG_TRACE("%s>\n",__func__);
}

void
migrate_settings_to_pixel_coordinates(cJSON* settings, int modelWidth, int modelHeight) {
	cJSON* version = cJSON_GetObjectItem(settings, "coordinateVersion");
	if (version && version->valueint >= 2) {
		return;  // Already migrated
	}

	LOG("Migrating settings from normalized to pixel coordinates...\n");

	// Migrate AOI
	cJSON* aoi = cJSON_GetObjectItem(settings, "aoi");
	if (aoi) {
		cJSON* x1 = cJSON_GetObjectItem(aoi, "x1");
		cJSON* y1 = cJSON_GetObjectItem(aoi, "y1");
		cJSON* x2 = cJSON_GetObjectItem(aoi, "x2");
		cJSON* y2 = cJSON_GetObjectItem(aoi, "y2");

		if (x1) x1->valueint = (int)(x1->valueint * modelWidth / 1000);
		if (y1) y1->valueint = (int)(y1->valueint * modelHeight / 1000);
		if (x2) x2->valueint = (int)(x2->valueint * modelWidth / 1000);
		if (y2) y2->valueint = (int)(y2->valueint * modelHeight / 1000);
	}

	// Migrate size filter
	cJSON* size = cJSON_GetObjectItem(settings, "size");
	if (size) {
		cJSON* x1 = cJSON_GetObjectItem(size, "x1");
		cJSON* y1 = cJSON_GetObjectItem(size, "y1");
		cJSON* x2 = cJSON_GetObjectItem(size, "x2");
		cJSON* y2 = cJSON_GetObjectItem(size, "y2");

		if (x1) x1->valueint = (int)(x1->valueint * modelWidth / 1000);
		if (y1) y1->valueint = (int)(y1->valueint * modelHeight / 1000);
		if (x2) x2->valueint = (int)(x2->valueint * modelWidth / 1000);
		if (y2) y2->valueint = (int)(y2->valueint * modelHeight / 1000);
	}

	cJSON_AddNumberToObject(settings, "coordinateVersion", 2);
	ACAP_Set_Config("settings", settings);
	LOG("Settings migration complete.\n");
}



int inferenceCounter = 0;
unsigned int inferenceAverage = 0;


gboolean ImageProcess(gpointer data);

/* HeavyX fix: upstream returns G_SOURCE_REMOVE on transient errors (capture
 * hiccup, settings mid-save), permanently killing detection. Reschedule the
 * idle source after a short delay instead. Never G_SOURCE_CONTINUE from the
 * error paths — an idle source would busy-spin the main loop. */
static gboolean
ImageProcessRestart(gpointer data) {
	(void)data;
	g_idle_add(ImageProcess, NULL);
	return G_SOURCE_REMOVE;
}

static gboolean
ImageProcessRetryLater(void) {
	g_timeout_add(2000, ImageProcessRestart, NULL);
	return G_SOURCE_REMOVE;
}

/* A frame could not be captured or processed. One-off errors are normal and
 * pass on their own; when nothing has worked for this long the stream or the
 * larod session is dead and will not come back by itself. */
#define RESTART_AFTER_SECONDS 30
static gint64 failing_since = 0;

static gboolean
ImageProcessFailed(const char* status, const char* error) {
	gint64 now = g_get_monotonic_time();
	if (!failing_since) {
		failing_since = now;
		LOG_WARN("%s: %s\n", status, error);
	}
	ACAP_STATUS_SetString("model","status", status);
	ACAP_STATUS_SetString("model","error", error);
	ACAP_STATUS_SetBool("model","state", 0);
	if (now - failing_since >= (gint64)RESTART_AFTER_SECONDS * G_USEC_PER_SEC) {
		restart_app(error);
		return G_SOURCE_REMOVE;
	}
	return ImageProcessRetryLater();
}

gboolean
ImageProcess(gpointer data) {
	LOG_TRACE("<%s\n",__func__);
	const char* label = "Undefined";
    struct timeval startTs, endTs;

	LOG_TRACE("%s: Start\n",__func__);

	if( !settings || !model )
		return ImageProcessRetryLater();

	LOG_TRACE("%s: Capture\n",__func__);
	VdoBuffer* buffer = Video_Capture_YUV();	
	
	if( !buffer )
		return ImageProcessFailed("Image capture failed", "Unable to capture video frames from camera");

	LOG_TRACE("%s: Image\n",__func__);
    gettimeofday(&startTs, NULL);
	cJSON* detections = Model_Inference(buffer);
    gettimeofday(&endTs, NULL);
	LOG_TRACE("%s: Done\n",__func__);

	if( !detections )
		return ImageProcessFailed("Inference failed", "The model could not process a frame");
	if( failing_since ) {
		LOG("Detection is running again\n");
		failing_since = 0;
		ACAP_STATUS_SetBool("model","state", 1);
	}

	unsigned int inferenceTime = (unsigned int)(((endTs.tv_sec - startTs.tv_sec) * 1000) + ((endTs.tv_usec - startTs.tv_usec) / 1000));
	inferenceCounter++;
	inferenceAverage += inferenceTime;
	if( inferenceCounter >= 10 ) {
		ACAP_STATUS_SetNumber(  "model", "averageTime", (int)(inferenceAverage / 10) );
		inferenceCounter = 0;
		inferenceAverage = 0;
	}

	double timestamp = ACAP_DEVICE_Timestamp();

	//Apply Transform detection data and apply user filters
	cJSON* processedDetections = cJSON_CreateArray();

	// Extract model dimensions for pixel coordinate system
	int modelWidth = cJSON_GetObjectItem(model,"modelWidth")?cJSON_GetObjectItem(model,"modelWidth")->valueint:640;
	int modelHeight = cJSON_GetObjectItem(model,"modelHeight")?cJSON_GetObjectItem(model,"modelHeight")->valueint:640;

	// AOI and Size are in pixel space relative to model dimensions
	cJSON* aoi = cJSON_GetObjectItem(settings,"aoi");
	unsigned int x1 = obj_int(aoi, "x1", 0);
	unsigned int y1 = obj_int(aoi, "y1", 0);
	unsigned int x2 = obj_int(aoi, "x2", modelWidth);
	unsigned int y2 = obj_int(aoi, "y2", modelHeight);

	cJSON* size = cJSON_GetObjectItem(settings,"size");
	unsigned int minWidth = obj_int(size, "x2", 0) - obj_int(size, "x1", 0);
	unsigned int minHeight = obj_int(size, "y2", 0) - obj_int(size, "y1", 0);

	if ((int)minWidth < 0)
		minWidth = (unsigned int)(-(int)minWidth);
	if ((int)minHeight < 0)
		minHeight = (unsigned int)(-(int)minHeight);

	int confidenceThreshold = cJSON_GetObjectItem(settings,"confidence")?cJSON_GetObjectItem(settings,"confidence")->valueint:50;
		
	cJSON* detection = detections->child;
	while(detection) {
		unsigned cx = 0;
		unsigned cy = 0;
		unsigned width = 0;
		unsigned height = 0;
		unsigned c = 0;
		label = "Undefined";
		cJSON* property = detection->child;
		while(property) {
			if( strcmp("c",property->string) == 0 ) {
				property->valueint = property->valuedouble * 100;
				property->valuedouble = property->valueint;
				c = property->valueint;
			}
			if( strcmp("x",property->string) == 0 ) {
				property->valueint = property->valuedouble * modelWidth;
				property->valuedouble = property->valueint;
				cx += property->valueint;
			}
			if( strcmp("y",property->string) == 0 ) {
				property->valueint = property->valuedouble * modelHeight;
				property->valuedouble = property->valueint;
				cy += property->valueint;
			}
			if( strcmp("w",property->string) == 0 ) {
				property->valueint = property->valuedouble * modelWidth;
				width = property->valueint;
				property->valuedouble = property->valueint;
				cx += property->valueint / 2;
			}
			if( strcmp("h",property->string) == 0 ) {
				property->valueint = property->valuedouble * modelHeight;
				height = property->valueint;
				property->valuedouble = property->valueint;
				cy += property->valueint / 2;
			}
			if( strcmp("label",property->string) == 0 ) {
				label = property->valuestring;
			}
			property = property->next;
		}
		
		//FILTER DETECTIONS
		// Coordinates are now in pixel space relative to model input (e.g., 640x640)
		// No transformation needed - filter directly in pixel coordinates
		unsigned int pixel_cx = cx;
		unsigned int pixel_cy = cy;
		unsigned int pixel_width = width;
		unsigned int pixel_height = height;

		int insert = 0;
		if( c >= confidenceThreshold )
			insert = 1;
		if( pixel_width < minWidth || pixel_height < minHeight )
			insert = 0;

		if (insert) {
			cJSON* aoiPolygon = cJSON_GetObjectItem(settings, "aoi_polygon");
			if (aoiPolygon && cJSON_IsArray(aoiPolygon) && cJSON_GetArraySize(aoiPolygon) >= 3) {
				insert = point_in_polygon(aoiPolygon, pixel_cx, pixel_cy);
			} else if (!(pixel_cx >= x1 && pixel_cx <= x2 && pixel_cy >= y1 && pixel_cy <= y2)) {
				insert = 0;
			}
		}

		// Check exclude area - if detection center is inside exclude box, ignore it
		if( insert ) {
			cJSON* excludePolygons = cJSON_GetObjectItem(settings, "exclude_polygons");
			if (excludePolygons && cJSON_IsArray(excludePolygons) && polygon_list_contains_point(excludePolygons, pixel_cx, pixel_cy)) {
				insert = 0;
			} else {
				cJSON* exclude = cJSON_GetObjectItem(settings,"exclude");
				if( exclude ) {
				unsigned int exclude_x1 = cJSON_GetObjectItem(exclude,"x1")?cJSON_GetObjectItem(exclude,"x1")->valueint:0;
				unsigned int exclude_y1 = cJSON_GetObjectItem(exclude,"y1")?cJSON_GetObjectItem(exclude,"y1")->valueint:0;
				unsigned int exclude_x2 = cJSON_GetObjectItem(exclude,"x2")?cJSON_GetObjectItem(exclude,"x2")->valueint:modelWidth;
				unsigned int exclude_y2 = cJSON_GetObjectItem(exclude,"y2")?cJSON_GetObjectItem(exclude,"y2")->valueint:modelHeight;
				
				if( pixel_cx >= exclude_x1 && pixel_cx <= exclude_x2 && pixel_cy >= exclude_y1 && pixel_cy <= exclude_y2 )
					insert = 0;
				}
			}
		}

		if (insert && !label_is_active(settings, label))
			insert = 0;
		//Add custom filter here.  Set "insert = 0" if you want to exclude the detection

		if( insert ) {
			cJSON_AddNumberToObject( detection, "timestamp", timestamp );
			cJSON_AddItemToArray(processedDetections, cJSON_Duplicate(detection,1));
		}
		detection = detection->next;
	}

	cJSON_Delete( detections );

	OVERLAY_Update( processedDetections, modelWidth, modelHeight );
	PTZ_Feed( processedDetections, modelWidth, modelHeight );
	Output( processedDetections, modelWidth, modelHeight );
	Model_Reset();

	cJSON_Delete(processedDetections);
	LOG_TRACE("%s>\n",__func__);
	return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------
 * SD Capture: download zip and clear endpoints
 * ------------------------------------------------------------------ */

static int sd_download_write(void* ctx, const void* buf, size_t len) {
    return ACAP_HTTP_Respond_Data((ACAP_HTTP_Response)ctx, len, buf);
}

/* GET sd_download[?after=<name>&count=N] -> streamed .tar, oldest first.
 * Batches chain through the X-HeavyX-Last / X-HeavyX-Remaining headers.
 * No sd_busy here: captures carry on (the name list is a snapshot), and
 * sd_clear cannot interleave because FastCGI requests run one at a time. */
static void HTTP_ENDPOINT_sd_download(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request) {
    char* after = (char*)ACAP_HTTP_Request_Param(request, "after");
    char* count_s = (char*)ACAP_HTTP_Request_Param(request, "count");
    int count = count_s ? atoi(count_s) : 0;
    free(count_s);

    int total = 0, remaining = 0;
    sd_tar_plan* plan = sd_tar_plan_create(after, count, &total, &remaining);
    free(after);
    if (!plan) {
        ACAP_HTTP_Respond_Error(response, 500, "Out of memory");
        return;
    }
    ACAP_HTTP_Respond_String(response,
        "Content-Type: application/x-tar\r\n"
        "Content-Disposition: attachment; filename=heavyx_export.tar\r\n"
        "Content-Length: %llu\r\n"
        "X-HeavyX-Total: %d\r\n"
        "X-HeavyX-Images: %d\r\n"
        "X-HeavyX-Remaining: %d\r\n"
        "X-HeavyX-Last: %s\r\n"
        "\r\n",
        sd_tar_plan_bytes(plan), total, sd_tar_plan_images(plan), remaining,
        sd_tar_plan_last(plan));
    if (!sd_tar_plan_write(plan, sd_download_write, (void*)response))
        LOG_WARN("%s: export aborted (client gone?)\n", __func__);
    sd_tar_plan_free(plan);
}

static void HTTP_ENDPOINT_sd_clear(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request) {
    const char* method = ACAP_HTTP_Get_Method(request);
    if (!method || strcmp(method, "POST") != 0) {
        /* It deletes everything: a link or an image tag must not trigger it */
        ACAP_HTTP_Respond_Error(response, 405, "Use POST");
        return;
    }
    if (sd_is_busy()) {
        ACAP_HTTP_Respond_Error(response, 503, "SD capture busy, try again later");
        return;
    }
    sd_set_busy(1);
    int cleared = sd_clear_directories();
    sd_image_count_reset();   /* writer keeps the count incrementally now */
    ACAP_STATUS_SetNumber("sd_capture", "count", sd_image_count_cached());
    sd_set_busy(0);
    if (!cleared) {
        ACAP_HTTP_Respond_Error(response, 500, "Some captures could not be deleted");
        return;
    }
    cJSON* ok = cJSON_CreateObject();
    cJSON_AddBoolToObject(ok, "ok", 1);
    ACAP_HTTP_Respond_JSON(response, ok);
    cJSON_Delete(ok);
}

static gboolean
signal_handler(gpointer user_data) {
    LOG("Received SIGTERM, initiating shutdown\n");
    if (main_loop && g_main_loop_is_running(main_loop)) {
        g_main_loop_quit(main_loop);
    }
    return G_SOURCE_REMOVE;
}

void
Main_MQTT_Subscription_Message(const char *topic, const char *payload) {
	LOG("Message arrived: %s %s\n",topic,payload);
}

void Main_MQTT_Status(int state) {
    char topic[64];
    cJSON* message = 0;
	LOG_TRACE("<%s\n",__func__);

    switch (state) {
        case MQTT_INITIALIZING:
            LOG("%s: Initializing\n", __func__);
            break;
        case MQTT_CONNECTING:
            LOG("%s: Connecting\n", __func__);
            break;
        case MQTT_CONNECTED:
            LOG("%s: Connected\n", __func__);
            snprintf(topic, sizeof(topic), "connect/%s", ACAP_DEVICE_Prop("serial"));
            message = cJSON_CreateObject();
            cJSON_AddTrueToObject(message, "connected");
            cJSON_AddStringToObject(message, "address", ACAP_DEVICE_Prop("IPv4"));
            MQTT_Publish_JSON(topic, message, 0, 1);
            cJSON_Delete(message);
            break;
        case MQTT_DISCONNECTING:
            snprintf(topic, sizeof(topic), "connect/%s", ACAP_DEVICE_Prop("serial"));
            message = cJSON_CreateObject();
            cJSON_AddFalseToObject(message, "connected");
            cJSON_AddStringToObject(message, "address", ACAP_DEVICE_Prop("IPv4"));
            MQTT_Publish_JSON(topic, message, 0, 1);
            cJSON_Delete(message);
            break;
        case MQTT_RECONNECTED:
            LOG("%s: Reconnected\n", __func__);
            break;
        case MQTT_DISCONNECTED:
            LOG("%s: Disconnect\n", __func__);
            break;
    }
	LOG_TRACE("%s>\n",__func__);
	
}

static gboolean
MAIN_STATUS_Timer() {
	ACAP_STATUS_SetNumber("device", "cpu", ACAP_DEVICE_CPU_Average());
	ACAP_STATUS_SetNumber("device", "network", ACAP_DEVICE_Network_Average());

	/* Publish our own resident memory. Added after a deploy on 2026-10-20 left
	 * the camera out of memory with no way to tell whether this app's heap was
	 * growing or something else was holding frames: there was no per-process
	 * number to look at, only a device-wide symptom. A monotonically rising
	 * rss over hours means we leak; flat means we do not. Cheap enough to
	 * publish every status tick, and it answers the question directly. */
	/* heapKB is the one that answers "are WE leaking": it is bytes currently
	 * handed out by malloc and nothing else, so a steady climb over hours is
	 * our own allocation, not page cache or video buffers. peakRssKB is a
	 * high-water mark, useful as a sanity check but it never falls.
	 * Both are plain library/syscalls -- /proc/self/statm was tried first and
	 * silently returned nothing inside the ACAP sandbox. */
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
	struct mallinfo2 mi = mallinfo2();
	ACAP_STATUS_SetNumber("device", "heapKB", (double)mi.uordblks / 1024.0);
	ACAP_STATUS_SetNumber("device", "arenaKB", (double)mi.arena / 1024.0);
#else
	struct mallinfo mi = mallinfo();
	ACAP_STATUS_SetNumber("device", "heapKB", (double)(unsigned)mi.uordblks / 1024.0);
	ACAP_STATUS_SetNumber("device", "arenaKB", (double)(unsigned)mi.arena / 1024.0);
#endif
	struct rusage ru;
	if (getrusage(RUSAGE_SELF, &ru) == 0)
		ACAP_STATUS_SetNumber("device", "peakRssKB", (double)ru.ru_maxrss);
	return TRUE;
}


int main(void) {
	setbuf(stdout, NULL);
	OVERLAY_Env(APP_PACKAGE);   /* before any other thread exists */
	unsigned int videoWidth = 800;
	unsigned int videoHeight = 600;

	openlog(APP_PACKAGE, LOG_PID|LOG_CONS, LOG_USER);

	ACAP( APP_PACKAGE, ConfigUpdate );
	LOG("------------ %s ----------\n",APP_PACKAGE);

	/* Lets the web pages tell a restarted app from one still shutting down */
	ACAP_STATUS_SetNumber("device", "started", ACAP_DEVICE_Timestamp());

	settings = ACAP_Get_Config("settings");
	if(!settings) {
		ACAP_STATUS_SetString("model","status","Configuration error");
		ACAP_STATUS_SetString("model","error","Unable to load application settings");
		ACAP_STATUS_SetBool("model","state", 0);
		LOG_WARN("No settings found\n");
		return 1;
	}

	model = Model_Setup();
	const char* json = cJSON_PrintUnformatted(model);
	if( json ) {
		LOG("Model settings: %s\n",json);
		free( (void*)json );
	}
	

	videoWidth = cJSON_GetObjectItem(model,"videoWidth")?cJSON_GetObjectItem(model,"videoWidth")->valueint:800;
	videoHeight = cJSON_GetObjectItem(model,"videoHeight")?cJSON_GetObjectItem(model,"videoHeight")->valueint:600;
	int modelWidth = cJSON_GetObjectItem(model,"modelWidth")?cJSON_GetObjectItem(model,"modelWidth")->valueint:640;
	int modelHeight = cJSON_GetObjectItem(model,"modelHeight")?cJSON_GetObjectItem(model,"modelHeight")->valueint:640;

	// Migrate settings if needed
	migrate_settings_to_pixel_coordinates(settings, modelWidth, modelHeight);
	migrate_legacy_regions_to_polygons(settings);

	if( model ) {
		ACAP_Set_Config("model", model );
		if( Video_Start_YUV( videoWidth, videoHeight ) ) {
			LOG("Video %ux%u started\n",videoWidth,videoHeight);
		} else {
			/* ImageProcess restarts the app if no frame arrives */
			LOG_WARN("Video stream for image capture failed\n");
		}
		g_idle_add(ImageProcess, NULL);
	} else {
		/* Usually the camera is still booting and larod or the web server is
		 * not ready yet. Stay up long enough for the web UI to show why. */
		/* Later on it is probably something that will not pass by itself, such
		 * as too little memory: do not keep loading the model over and over. */
		int wait = ACAP_DEVICE_Uptime() < 900 ? 60 : 600;
		LOG_WARN("Model setup failed - trying again in %d s\n", wait);
		ACAP_STATUS_SetString("model", "status", "The model could not be started");
		g_timeout_add_seconds(wait, restart_acap_cb, "model setup failed");
	}
	ACAP_HTTP_Node("model", HTTP_ENDPOINT_model);
	ACAP_HTTP_Node("sd_download", HTTP_ENDPOINT_sd_download);
	ACAP_HTTP_Node("sd_clear", HTTP_ENDPOINT_sd_clear);
	Output_init();
	/* Must come up before the first capture tick: without it, captures are
	 * dropped rather than written (see Output_helpers.c). */
	if (!sd_writer_start())
		LOG_WARN("SD capture writer unavailable - training capture disabled\n");
	OVERLAY_Init( settings );
	PTZ_Init( settings );
	MQTT_Init( Main_MQTT_Status, Main_MQTT_Subscription_Message  );
	ACAP_Set_Config("mqtt", MQTT_Settings() );
	
	ACAP_DEVICE_CPU_Average();
	ACAP_DEVICE_Network_Average();
	g_timeout_add_seconds( 60 , MAIN_STATUS_Timer, NULL );

    LOG("Entering main loop\n");
	main_loop = g_main_loop_new(NULL, FALSE);
    GSource *signal_source = g_unix_signal_source_new(SIGTERM);
    if (signal_source) {
		g_source_set_callback(signal_source, signal_handler, NULL, NULL);
		g_source_attach(signal_source, NULL);
	} else {
		LOG_WARN("Signal detection failed");
	}
	LOG_TRACE("%s>\n",__func__);	
    g_main_loop_run(main_loop);
	LOG("Terminating and cleaning up %s\n",APP_PACKAGE);

	/* Restarting is how the app recovers from a broken video stream or AI
	 * chip session, and the calls below talk to exactly those services. If one
	 * never returns, end anyway: SIGALRM kills the process and it is respawned. */
	alarm(60);

	/* First what the camera would otherwise be left holding, then whatever
	 * may have to wait for the network. */
	OVERLAY_Cleanup();
	sd_writer_stop();   /* flush any capture still queued before teardown */
	Model_Cleanup();
	PTZ_Cleanup();
	Main_MQTT_Status(MQTT_DISCONNECTING); //Send graceful disconnect message
	MQTT_Cleanup();
	output_http_stop();
    ACAP_Cleanup();
    closelog();

    return exit_code;
}
