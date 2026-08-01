/* -*-  Mode: C++; c-file-style: "gnu"; indent-tabs-mode:nil; -*- */
/*
 * Copyright (c) 2022 Communication Networks Institute at TU Dortmund University
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation;
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 *
 * Author: Tim Gebauer <tim.gebauer@tu-dortmund.de>
 */


#include "nb-iot-energy.h"
namespace ns3{

void NbiotChip::SetDownlinkPower(double power){
    m_downlinkPower = power;
}
void NbiotChip::SetUplinkPower(double power){
    m_uplinkPower = power;
}
void NbiotChip::SetEdrxPower(double power){
    m_edrxPower = power;
}
void NbiotChip::SetDrxPower(double power){
    m_drxPower = power;
}
void NbiotChip::SetPsmPower(double power){
    m_psmPower = power;
}
void NbiotChip::SetIdlePower(double power){
    m_idlePower = power;
}
double NbiotChip::GetDownlinkPower() const {
    return m_downlinkPower;
}
double NbiotChip::GetUplinkPower() const {
    return m_uplinkPower;
}
double NbiotChip::GetEdrxPower() const {
    return m_edrxPower;
}
double NbiotChip::GetDrxPower() const {
    return m_drxPower;
}
double NbiotChip::GetPsmPower() const {
    return m_psmPower;
}
double NbiotChip::GetIdlePower() const {
    return m_idlePower;
}
NbiotEnergyModel::~NbiotEnergyModel(){
    DoNotifyStateChange(PowerState::OFF);
}

NbiotEnergyModel::PowerState 
NbiotEnergyModel::DoGetState(){
    return m_lastState;
}

void NbiotEnergyModel::SetImsi(uint32_t imsi){
    m_imsi = imsi;
}
uint32_t
NbiotEnergyModel::GetImsi() const
{
    return m_imsi;
}
double
NbiotEnergyModel::GetEnergyInitial() const
{
    return m_initialEnergyJ;
}
void
NbiotEnergyModel::SetInitialEnergyJ(double joules)
{
    m_initialEnergyJ = joules;
    m_remainingEnergyJ = joules;
}
void
NbiotEnergyModel::SetPsmPower(double watts)
{
    m_module.SetPsmPower(watts);
}
void
NbiotEnergyModel::SetDrxPower(double watts)
{
    m_module.SetDrxPower(watts);
}
void
NbiotEnergyModel::SetEdrxPower(double watts)
{
    m_module.SetEdrxPower(watts);
}
void
NbiotEnergyModel::SetUplinkPower(double watts)
{
    m_module.SetUplinkPower(watts);
}
void
NbiotEnergyModel::SetDownlinkPower(double watts)
{
    m_module.SetDownlinkPower(watts);
}
void
NbiotEnergyModel::SetIdlePower(double watts)
{
    m_module.SetIdlePower(watts);
}
double
NbiotEnergyModel::GetPsmPower() const
{
    return m_module.GetPsmPower();
}
double
NbiotEnergyModel::GetDrxPower() const
{
    return m_module.GetDrxPower();
}
double
NbiotEnergyModel::GetEdrxPower() const
{
    return m_module.GetEdrxPower();
}
double
NbiotEnergyModel::GetUplinkPower() const
{
    return m_module.GetUplinkPower();
}
double
NbiotEnergyModel::GetDownlinkPower() const
{
    return m_module.GetDownlinkPower();
}
double
NbiotEnergyModel::GetIdlePower() const
{
    return m_module.GetIdlePower();
}
double
NbiotEnergyModel::GetEnergySpendInState(PowerState state) const
{
    auto it = m_energySpendInState.find(state);
    return (it == m_energySpendInState.end()) ? 0.0 : it->second;
}
double
NbiotEnergyModel::GetTimeSpendInStateMs(PowerState state) const
{
    auto it = m_timeSpendInState.find(state);
    return (it == m_timeSpendInState.end()) ? 0.0 : it->second;
}
const char*
NbiotEnergyModel::PowerStateToString(PowerState state)
{
    switch (state)
    {
    case PowerState::RRC_CONNECTED_IDLE:
        return "RRC_CONNECTED_IDLE";
    case PowerState::RRC_CONNECTED_RECEIVING_NPDSCH:
        return "RRC_CONNECTED_RECEIVING_NPDSCH";
    case PowerState::RRC_CONNECTED_RECEIVING_NPDCCH:
        return "RRC_CONNECTED_RECEIVING_NPDCCH";
    case PowerState::RRC_CONNECTED_SENDING_NPRACH:
        return "RRC_CONNECTED_SENDING_NPRACH";
    case PowerState::RRC_CONNECTED_SENDING_NPUSCH:
        return "RRC_CONNECTED_SENDING_NPUSCH";
    case PowerState::RRC_CONNECTED_SENDING_NPUSCH_F2:
        return "RRC_CONNECTED_SENDING_NPUSCH_F2";
    case PowerState::RRC_SUSPENDED_DRX:
        return "RRC_SUSPENDED_DRX";
    case PowerState::RRC_SUSPENDED_EDRX:
        return "RRC_SUSPENDED_EDRX";
    case PowerState::RRC_SUSPENDED_PSM:
        return "RRC_SUSPENDED_PSM";
    case PowerState::OFF:
        return "OFF";
    }
    return "UNKNOWN";
}
void NbiotEnergyModel::DoNotifyStateChange(PowerState newState){
    Time stateTime = (Simulator::Now()-m_lastStateChange); // subframes are [ms] and we need [s]
    double lostEnergy = 0; // Energy in [Ws] or [J]
    m_states.push_back(std::pair<PowerState,uint32_t>(newState,Simulator::Now().GetMilliSeconds()));
    switch (m_lastState)
    {
    case PowerState::RRC_CONNECTED_IDLE:
        lostEnergy = m_module.GetIdlePower()*stateTime.GetSeconds(); // Energy in [Ws] or [J]
        break;
    case PowerState::RRC_CONNECTED_RECEIVING_NPDCCH:
    case PowerState::RRC_CONNECTED_RECEIVING_NPDSCH:
        lostEnergy = m_module.GetDownlinkPower()*stateTime.GetSeconds();
        break;
    case PowerState::RRC_CONNECTED_SENDING_NPRACH:
    case PowerState::RRC_CONNECTED_SENDING_NPUSCH:
    case PowerState::RRC_CONNECTED_SENDING_NPUSCH_F2:
        lostEnergy = m_module.GetUplinkPower()*stateTime.GetSeconds();
        break;
    case PowerState::RRC_SUSPENDED_EDRX:
        lostEnergy = m_module.GetEdrxPower()*stateTime.GetSeconds();
        break;
    case PowerState::RRC_SUSPENDED_DRX:
        lostEnergy = m_module.GetDrxPower()*stateTime.GetSeconds();
        break;
    case PowerState::RRC_SUSPENDED_PSM:
        lostEnergy = m_module.GetPsmPower()*stateTime.GetSeconds();
        break;
    default:
        break;
    }
    m_lastStateChange = Simulator::Now();
    m_remainingEnergyJ -= lostEnergy;
    if (m_remainingEnergyJ < 0.0)
      {
        m_remainingEnergyJ = 0.0;
      }
    m_timeSpendInState[m_lastState] += stateTime.GetMilliSeconds();
    m_energySpendInState[m_lastState] += lostEnergy;
    m_lastState = newState;

}
double NbiotEnergyModel::GetEnergyRemaining(){
    // Update Power when reading
    DoNotifyStateChange(m_lastState);
    return m_remainingEnergyJ;
}
double NbiotEnergyModel::GetEnergyRemainingFraction(){
    // Update Power when reading
    DoNotifyStateChange(m_lastState);
    return (m_initialEnergyJ > 0.0) ? (m_remainingEnergyJ / m_initialEnergyJ) : 0.0;
}
}
