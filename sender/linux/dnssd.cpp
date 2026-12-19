/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* DNS-SD through the Avahi daemon, which answers mDNS for the whole machine. */
#include "announce.hpp"

#ifndef HAVE_AVAHI

std::unique_ptr<dnssd> dnssd::make(std::string &err)
{
    err = "this ravenna-tx was built without Avahi; install libavahi-client-dev and build it again";
    return nullptr;
}

#else

#include <avahi-client/client.h>
#include <avahi-client/publish.h>
#include <avahi-common/alternative.h>
#include <avahi-common/error.h>
#include <avahi-common/malloc.h>
#include <avahi-common/thread-watch.h>

#include <net/if.h>

namespace {

constexpr char TYPE[] = "_rtsp._tcp";
constexpr char SUBTYPE[] = "_ravenna_session._sub._rtsp._tcp";

class avahi_dnssd : public dnssd {
public:
    ~avahi_dnssd() override
    {
        if (poll_) avahi_threaded_poll_stop(poll_);
        if (client_) avahi_client_free(client_);    /* and its group */
        if (poll_) avahi_threaded_poll_free(poll_);
    }

    bool publish(const std::string &iface, const std::vector<std::string> &names, int port,
                 std::function<void(size_t, const std::string &)> renamed,
                 std::function<void(const std::string &)> said, std::string &err) override
    {
        asked_ = names_ = names;
        port_ = port;
        renamed_ = std::move(renamed);
        said_ = std::move(said);
        index_ = (int)if_nametoindex(iface.c_str());
        if (index_ == 0) index_ = AVAHI_IF_UNSPEC;
        poll_ = avahi_threaded_poll_new();
        if (!poll_) {
            err = "Avahi: out of memory";
            return false;
        }
        if (!connect(err) || avahi_threaded_poll_start(poll_) < 0) {
            if (err.empty()) err = "Avahi: no thread";
            return false;
        }
        return true;
    }

private:
    /* The daemon need not run yet: Avahi tells when it does. */
    bool connect(std::string &err)
    {
        int e = 0;
        client_ = avahi_client_new(avahi_threaded_poll_get(poll_), AVAHI_CLIENT_NO_FAIL, on_client, this, &e);
        if (!client_) err = std::string("Avahi: ") + avahi_strerror(e);
        return client_ != nullptr;
    }

    static void on_client(AvahiClient *c, AvahiClientState state, void *self)
    {
        auto *d = static_cast<avahi_dnssd *>(self);
        switch (state) {
        case AVAHI_CLIENT_S_RUNNING:
            d->add(c);
            break;
        case AVAHI_CLIENT_S_COLLISION:      /* of the host's name: it will get another */
        case AVAHI_CLIENT_S_REGISTERING:
            if (d->group_) avahi_entry_group_reset(d->group_);
            break;
        case AVAHI_CLIENT_FAILURE: {
            const int e = avahi_client_errno(c);
            d->say(std::string("Bonjour: ") + avahi_strerror(e)
                   + (e == AVAHI_ERR_DISCONNECTED ? "; the streams are announced again when avahi-daemon is back" : ""));
            if (e != AVAHI_ERR_DISCONNECTED) break;
            avahi_client_free(c);
            d->client_ = nullptr;
            d->group_ = nullptr;
            std::string err;
            if (!d->connect(err)) d->say(err);
            break;
        }
        case AVAHI_CLIENT_CONNECTING:
            if (!d->waiting_) d->say("Bonjour: waiting for avahi-daemon, which announces the streams");
            d->waiting_ = true;
            break;
        }
    }

    static void on_group(AvahiEntryGroup *, AvahiEntryGroupState state, void *self)
    {
        auto *d = static_cast<avahi_dnssd *>(self);
        if (state == AVAHI_ENTRY_GROUP_ESTABLISHED) {
            d->say("announced over Bonjour as Ravenna sessions: " + d->names_.front()
                   + (d->names_.size() > 1 ? " to " + d->names_.back() : ""));
        } else if (state == AVAHI_ENTRY_GROUP_COLLISION) {
            /* It does not say which name another sender has: all get the next. */
            for (size_t i = 0; i < d->names_.size(); i++) d->rename(i);
            d->add(d->client_);
        } else if (state == AVAHI_ENTRY_GROUP_FAILURE) {
            d->say(std::string("Bonjour: ") + avahi_strerror(avahi_client_errno(d->client_)));
        }
    }

    void rename(size_t i)
    {
        char *next = avahi_alternative_service_name(names_[i].c_str());
        names_[i] = next;
        avahi_free(next);
        if (renamed_) renamed_(i, names_[i]);
        say("Bonjour: the name " + asked_[i] + " is taken on this network; announced as " + names_[i]);
    }

    void add(AvahiClient *c)
    {
        if (!group_) group_ = avahi_entry_group_new(c, on_group, this);
        if (!group_) {
            say(std::string("Bonjour: ") + avahi_strerror(avahi_client_errno(c)));
            return;
        }
        avahi_entry_group_reset(group_);
        for (size_t i = 0; i < names_.size(); i++) {
            int e = AVAHI_ERR_COLLISION;
            /* Taken by a program on this machine: said at once. */
            for (int tries = 0; e == AVAHI_ERR_COLLISION && tries < 20; tries++) {
                e = avahi_entry_group_add_service(group_, index_, AVAHI_PROTO_INET, (AvahiPublishFlags)0,
                                                  names_[i].c_str(), TYPE, nullptr, nullptr, (uint16_t)port_, nullptr);
                if (e == AVAHI_ERR_COLLISION) rename(i);
            }
            if (e >= 0)
                e = avahi_entry_group_add_service_subtype(group_, index_, AVAHI_PROTO_INET, (AvahiPublishFlags)0,
                                                          names_[i].c_str(), TYPE, nullptr, SUBTYPE);
            if (e < 0) {
                say("Bonjour: " + names_[i] + ": " + avahi_strerror(e));
                return;
            }
        }
        const int e = avahi_entry_group_commit(group_);
        if (e < 0) say(std::string("Bonjour: ") + avahi_strerror(e));
    }

    void say(const std::string &text) const
    {
        if (said_) said_(text);
    }

    AvahiThreadedPoll *poll_ = nullptr;
    AvahiClient *client_ = nullptr;
    AvahiEntryGroup *group_ = nullptr;
    std::vector<std::string> asked_, names_;
    int port_ = 0, index_ = 0;
    bool waiting_ = false;
    std::function<void(size_t, const std::string &)> renamed_;
    std::function<void(const std::string &)> said_;
};

}  // namespace

std::unique_ptr<dnssd> dnssd::make(std::string &)
{
    return std::make_unique<avahi_dnssd>();
}

#endif
