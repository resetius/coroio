#include "actor.hpp"

#include <stdexcept>

namespace NNet {
namespace NActors {

void ICoroActor::Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx)
{
    auto async = ctx->StartAsync();
    auto future = CoReceive(messageId, std::move(blob), std::move(ctx));
    if (!future.done()) {
        async.Commit(std::move(future));
    }
}

TActorContext::TAsync TActorContext::StartAsync()
{
    return TAsync{Runtime, Self_.ActorId()};
}

void TActorContext::TAsync::Commit(TFuture<void>&& future)
{
    Runtime_->AddPendingFuture(ActorId_, std::move(future));
}

#ifndef _WIN32
std::unique_ptr<INotifier> IActorRuntime::CreateNotifier() {
    if (!Poller) {
        throw std::logic_error("creating a notifier requires a poller");
    }
    return Poller->CreateNotifier();
}

std::unique_ptr<INotifier> TActorContext::CreateNotifier() {
    return Runtime->CreateNotifier();
}
#endif

void TActorContext::Send(TActorId to, TMessageId messageId, TBlob blob)
{
    Runtime->Send(Self(), to, messageId, std::move(blob));
}

void TActorContext::Forward(TActorId to, TMessageId messageId, TBlob blob)
{
    Runtime->Send(Sender(), to, messageId, std::move(blob));
}

void TActorContext::SendAs(TActorId from, TActorId to, TMessageId messageId, TBlob blob)
{
    Runtime->Send(from, to, messageId, std::move(blob));
}

TEvent TActorContext::Schedule(TTime when, TActorId sender, TActorId recipient, TMessageId messageId, TBlob blob)
{
    return Runtime->Schedule(when, sender, recipient, messageId, std::move(blob));
}

void TActorContext::Cancel(TEvent event)
{
    Runtime->Cancel(event);
}

TActorId TActorContext::Register(std::unique_ptr<IActor> actor)
{
    return Runtime->Register(std::move(actor));
}

} // namespace NActors
} // namespace NNet