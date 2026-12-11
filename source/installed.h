#pragma once

int installed_matches(const char *id, const char *version, const char hash[65]);
int installed_store(const char *id, const char *version, const char hash[65]);
