#include "ai_status.h"
#include <iostream>
#include <atomic>
#include <thread>
#include <stdexcept>

using namespace poppy;
namespace {
void check(bool value,const char* message){if(!value)throw std::runtime_error(message);}
const std::string id="0123456789abcdef0123456789abcdef";
AiEvent event(const char* body,bool activity=false){const auto value=parseAiEvent(id,activity,body);check(value.has_value(),"Valid hook rejected");return *value;}
void transitions(){
    AiStatus status;
    check(!status.apply(event(R"({"status":"running","onlyIfActive":true})"),1,false),"Conditional start activated an idle shell");
    status.apply(event(R"({"status":"running"})"),2,false);
    check(status.state==AiState::Running && status.detected && !status.unread && status.source==AiSource::Hook && status.confidence==AiConfidence::Confirmed,"Start did not establish confirmed hook status");
    status.apply(event(R"({"status":"waiting","activityText":"choose"})"),3,false);
    check(status.state==AiState::Waiting && status.unread,"Hidden waiting notification was lost");
    status.acknowledge();check(status.state==AiState::Waiting && !status.unread,"Acknowledging changed the AI state");
    status.apply(event(R"({"status":"running","onlyIfActive":true})"),4,true);
    status.apply(event(R"({"status":"completed","activityText":"done"})"),5,false);
    check(status.state==AiState::Completed && status.unread,"Completion did not notify");
    check(!status.apply(event(R"({"status":"running","onlyIfActive":true})"),6,false),"Late conditional resume overwrote completion");
    check(!status.apply(event(R"({"activityText":"late"})",true),7,false) && status.activity=="done","Late activity overwrote completion");
    status.acknowledge();check(status.state==AiState::Completed,"Selecting a terminal cleared completed state");
    status.apply(event(R"({"status":"running"})"),8,false);
    status.apply(event(R"({"status":"interrupted","onlyIfActive":true})"),9,false);
    check(status.state==AiState::Paused,"Interrupt was not preserved");
    check(!status.apply(event(R"({"status":"running","onlyIfActive":true})"),10,false),"Late resume overwrote interruption");
    status.apply(event(R"({"status":"none"})"),11,false);
    check(status.state==AiState::Idle && !status.unread && !status.detected && status.activity.empty(),"none did not clear the status and activity");
    status.apply(event(R"({"status":"running"})"),12,true);
    status.apply(event(R"({"activityText":"completed? approval?"})",true),13,true);
    check(status.state==AiState::Running && status.activity=="completed? approval?","Activity text inferred a state");
    check(status.changedAt==12,"Activity changed the transition timestamp");
}
void restart(){
    // A reattached host replays its current state to the restarted UI.
    AiStatus seen; seen.restore(AiState::Completed,false);
    seen.apply(event(R"({"status":"completed","activityText":"done"})"),1,false);
    check(seen.state==AiState::Completed && seen.detected && !seen.unread && seen.activity=="done","Replay after restart marked a seen turn unread");
    AiStatus unseen; unseen.restore(AiState::Waiting,true);
    unseen.apply(event(R"({"status":"waiting"})"),1,false);
    check(unseen.unread,"Restart lost an unseen notification");
    AiStatus moved; moved.restore(AiState::Running,false);
    moved.apply(event(R"({"status":"completed"})"),1,false);
    check(moved.unread,"A turn finished during restart was not notified");
    AiStatus idle; idle.restore(AiState::Idle,true);
    check(!idle.detected && !idle.unread,"An idle restore was detected");
}
void indicator(){
    using poppy::ShellCommandState; using poppy::ShellCommandStatus;
    AiStatus none;
    check(terminalIndicator(none,{})==AiState::Idle,"A shell without commands showed a state");
    check(terminalIndicator(none,{ShellCommandState::Running,5})==AiState::Running,"A running command did not spin");
    check(terminalIndicator(none,{ShellCommandState::Succeeded,6})==AiState::Completed,"A successful command was not completed");
    check(terminalIndicator(none,{ShellCommandState::Failed,6})==AiState::Failed,"A failed command was not failed");
    // An AI CLI is itself the running shell command; its hooks are more specific.
    AiStatus ai; ai.apply(event(R"({"status":"waiting"})"),7,true);
    check(terminalIndicator(ai,{ShellCommandState::Running,5})==AiState::Waiting,"A running command hid the AI inside it");
    AiStatus repeated; repeated.apply(event(R"({"status":"none"})"),7,true);
    check(terminalIndicator(repeated,{ShellCommandState::Running,5})==AiState::Idle,"An idle AI inside a command showed the command spinner");
    check(terminalIndicator(ai,{ShellCommandState::Succeeded,9})==AiState::Completed,"The AI hid a later command result");
    check(terminalIndicator(ai,{ShellCommandState::Running,9})==AiState::Running,"The AI hid a later command");
    // Both states restored after a restart: prefer the AI's.
    AiStatus restored; restored.restore(AiState::Waiting,false);
    check(terminalIndicator(restored,{ShellCommandState::Running,0})==AiState::Waiting,"A restored command hid the restored AI");
    // A shell back at its prompt has no AI CLI running, even if the AI's
    // running state was reported (or replayed after a restart) more recently.
    AiStatus stale; stale.apply(event(R"({"status":"running"})"),7,true);
    check(terminalIndicator(stale,{ShellCommandState::Succeeded,0})==AiState::Completed,"A replayed running AI hid the shell prompt");
    check(terminalIndicator(stale,{ShellCommandState::Failed,5})==AiState::Failed,"A running AI hid the failed command that ended it");
    check(poppy::staleAi(stale,{ShellCommandState::Succeeded,0}) && !poppy::staleAi(stale,{ShellCommandState::Running,0}) && !poppy::staleAi(stale,{}),"Stale AI detection");
    AiStatus finished; finished.apply(event(R"({"status":"completed"})"),7,true);
    check(terminalIndicator(finished,{ShellCommandState::Failed,5})==AiState::Completed && !poppy::staleAi(finished,{ShellCommandState::Failed,5}),"A finished AI turn reported later was hidden");
}
void aggregation(){
    AiStatus complete,running,waiting,paused,shell;
    complete.apply(event(R"({"status":"completed"})"),1,false);
    running.apply(event(R"({"status":"running"})"),2,false);
    waiting.apply(event(R"({"status":"waiting"})"),3,false);
    paused.apply(event(R"({"status":"interrupted"})"),4,false);
    auto result=summarizeAi({complete,running,waiting,paused,shell});
    check(result.state==AiState::Waiting && result.unread && result.counts[static_cast<size_t>(AiState::Running)]==1 && result.counts[static_cast<size_t>(AiState::Idle)]==0,"Mixed AI/shell aggregation is incorrect");
    check(result.unreadCount==3,"Unread terminals were not counted");
    check(summarizeAi({complete,running,paused}).state==AiState::Running,"Completed/interrupted masked a running AI");
    check(summarizeAi({complete,paused}).state==AiState::Paused,"Completion masked interruption");
}
void activityAggregation(){
    AiStatus complete,running,waiting,newer,shell;
    complete.apply(event(R"({"status":"completed","activityText":"Old result"})"),1,false);
    running.apply(event(R"({"status":"running","activityText":"日本語の進捗\n2行目"})"),2,false);
    waiting.apply(event(R"({"status":"waiting","activityText":"Needs a response"})"),3,false);
    check(summarizeAi({complete,running,shell}).activity=="日本語の進捗\n2行目","Project lost the running AI message or displayed a completed result");
    check(summarizeAi({complete,running,waiting}).activity=="Needs a response","Project message does not match its representative state");
    newer.apply(event(R"({"status":"running","activityText":"New turn"})"),4,false);
    check(summarizeAi({newer,running}).activity=="New turn" && summarizeAi({running,newer}).activity=="New turn","Same-state messages depend on terminal order");
    running.apply(event(R"({"status":"running"})"),5,false);
    check(summarizeAi({complete,running}).activity.empty(),"A new turn reused another terminal's old message");
    running.apply(event(R"({"status":"none"})"),6,false);
    check(summarizeAi({running,shell}).activity.empty(),"An inactive AI retained a project message");
    check(summarizeAi({complete}).activity=="Old result","Completion lost its result message");
}
void delivery(){
    const std::string other="fedcba9876543210fedcba9876543210";
    std::atomic<unsigned> wakeups{0};
    AiEventQueue queue([&]{++wakeups;});
    check(!queue.publish(id,false,R"({"status":"running"})") && !wakeups,"Unregistered terminal accepted a notification");
    queue.add(id); queue.add(other);
    check(queue.publish(other,false,R"({"status":"waiting"})"),"Second terminal notification failed");
    check(queue.publish(id,false,R"({"status":"running"})"),"First terminal notification failed");
    const auto routed=queue.drain();
    check(routed.size()==2 && routed[0].sessionId==other && routed[1].sessionId==id && wakeups==2,"Notification routing or UI wakeups changed");
    check(queue.publish(id,true,R"({"activityText":"日本語"})"),"Unicode activity rejected");
    const auto activity=queue.drain();
    check(activity.size()==1 && !activity[0].state && activity[0].activity=="日本語","Activity altered state or lost Unicode");
    const auto before=wakeups.load();
    check(!queue.publish(id,false,R"({"status":"bad"})") && wakeups==before,"Invalid notification woke the UI");
    for(unsigned i=0;i<1024;++i) check(queue.publish(id,false,R"({"status":"running"})"),"Queue filled below its budget");
    check(!queue.publish(id,false,R"({"status":"running"})"),"Unbounded notification queue");
    queue.remove(id);
    check(queue.drain().empty(),"Closed terminal retained queued notifications");
    check(!queue.publish(id,false,R"({"status":"completed"})"),"Late notification for a closed terminal accepted");
    check(queue.publish(other,false,R"({"status":"running"})"),"Closing one terminal removed another registration");
    queue.drain(); queue.add(id);
    std::atomic<bool> accepted{true};
    auto send=[&](const std::string& target){for(unsigned i=0;i<500;++i) if(!queue.publish(target,false,R"({"status":"running"})")) accepted=false;};
    std::thread first(send,id),second(send,other); first.join(); second.join();
    const auto concurrent=queue.drain(); unsigned a=0,b=0;
    for(const auto& item:concurrent){if(item.sessionId==id) ++a; else if(item.sessionId==other) ++b;}
    check(accepted && a==500 && b==500,"Concurrent pipe readers lost or mixed notifications");
}

void validation(){
    for(const auto body:{"{}","[]",R"({"status":"failed"})",R"({"status":"running","status":"completed"})",R"({"status":"running","onlyIfActive":"true"})",R"({"status":"waiting","activityText":3})",R"({"status":"running"}garbage)",R"({"status":"running","activityText":"\ud800"})",R"({"status":"running","activityText":"\uDC00"})",R"({"status":"running","x":{}})"})check(!parseAiEvent(id,false,body),"Malformed/unsupported hook accepted");
    check(!parseAiEvent("ABC",false,R"({"status":"running"})"),"Unregistered ID syntax accepted");
    check(!parseAiEvent(id,true,R"({"status":"running","activityText":"bad"})"),"Activity endpoint accepted status");
    auto value=event(R"({"status":"waiting","activityText":"日本語 \ud83d\ude00\nline"})");
    check(value.activity=="日本語 😀\nline","Unicode JSON was decoded incorrectly");
    check(!parseAiEvent(id,false,"{\"status\":\"running\",\"activityText\":"+jsonString(std::string(513,'a'))+"}"),"Oversized activity accepted");
    check(!parseAiEvent(id,false,std::string(8193,' ')),"Oversized request accepted");
    check(!parseAiEvent(id,false,"{\"status\":\"running\",\"activityText\":\"\xc0\x80\"}"),"Invalid UTF-8 accepted");
    check(parseAiEvent(id,false,"{\"status\":\"running\",\"activityText\":"+jsonString("quotes \" slash \\ newline\n")+"}").has_value(),"Escaped JSON was rejected");
}
}
int main(){try{transitions();restart();indicator();aggregation();activityAggregation();validation();delivery();std::cout<<"AI status tests passed\n";}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
