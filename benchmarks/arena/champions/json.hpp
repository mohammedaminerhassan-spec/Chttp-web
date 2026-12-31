#include <rapidjson/writer.h>
#include <rapidjson/stringbuffer.h>
#include <string>

inline std::string encode_message() {
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    writer.StartObject();
    writer.Key("message");
    writer.String("Hello, World!");
    writer.EndObject();
    return {buffer.GetString(), buffer.GetSize()};
}
